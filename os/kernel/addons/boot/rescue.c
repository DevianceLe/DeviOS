/* rescue.c -- THE MODULE rescue (rescue.ko): the kernel's rescue screen
 * (before it, the rescue display, a backend for the
 * kernel's window toolkit).  In the core's own image
 * (bootmods.h), so it is there when the drive is not; the core's side is
 * rescuehook.c.
 *
 * A text console drawn straight into the back buffer in the one built-in
 * face (font_data.c: the mono ASCII face) and the purple retro colours: no
 * toolkit, no windows, no pictures, no compositor process.  It shows "The
 * desktop is not running" and why, the last lines of the kernel log (kept
 * up to date), and a shell: /bin/dvsh on a pseudo-terminal, /bin/bash when
 * dvsh cannot run (both are Linux programs: they need the file system and
 * linux.ko), and when neither runs, the kernel's own few commands (help, ls,
 * cat, dmesg, ps, kill, desktop, sh, reboot, poweroff).
 *
 * kdisp.c decides when it has the screen: dv-compositor missing, ended or
 * not drawing for 20 s, and Ctrl+Alt+Shift+T (the same keys give the desktop
 * back).  The shell starts when the screen first shows (not in installer
 * mode) and keeps running while the desktop is back; `exit` in it gives the
 * desktop back when the desktop runs.
 *
 * The console understands what dvsh's and bash's line editors send to a
 * VT100: CR, LF, BS, TAB, CSI A B C D G H f J K m n (colours: the 16 ANSI
 * ones, foreground only); other escapes are skipped.  Shift+PgUp/PgDn and the
 * wheel scroll back RB_SB lines.
 *
 * Markers: "rescue: shown (why)", "rescue: hidden", "term: rescue terminal
 * pid N (shell PATH)" (the old Rescue Terminal's marker, kept for the tests),
 * "rescue: shell ended (status N)", "rescue: built-in commands (why)",
 * "rescue: command <name>".  Command line: rescue.builtin (tests) skips the
 * shells and gives the built-in commands at once. */
#include <stdint.h>
#include <stddef.h>
#include "klib.h"
#include "debug.h"
#include "clock.h"
#include "vga.h"
#include "font.h"
#include "input.h"
#include "vfs.h"
#include "r3apps.h"
#include "shells.h"
#include "kdisp.h"
#include "kcursor.h"
#include "devwm.h"
#include "net.h"            /* power_request */
#include "rescueops.h"
#include "module.h"
#include "bootmods.h"       /* MOD_F_STAYS */

int install_active(void);

/* the purple retro palette */
#define C_BG     0x081414u
#define C_HEAD   0x0E2624u
#define C_PANEL  0x0C1E1Eu
#define C_ACCENT 0x159A96u
#define C_GLOW   0x4FE0D2u
#define C_TEXT   0xE4F4F0u
#define C_DIM    0x9CC4BCu
#define C_WARN   0xF2B544u
#define C_ERR    0xF0506Eu
#define C_CURSOR 0x7CE8DCu
static const uint32_t ansi[16] = {
    0x3C6460, 0xF0506E, 0x34C3A0, 0xF2B544, 0x7C94F4, 0xD070E0, 0x50C8E0, C_TEXT,
    0x6A9C96, 0xFF7890, 0x60E0C0, 0xFFD070, 0x9CB0FF, 0xE898F0, 0x80E0F0, 0xFFFFFF,
};

#define PAD    32
#define LOGN   8           /* log lines shown */
#define RB_SB  400         /* scrollback lines */
#define LINE_MAX_B 240     /* the built-in commands' line */
#define QUICK_MS 3000      /* a shell that fails this soon is not tried again */

static const struct font *F = &font_mono;
static int cw, lh;                         /* cell size */
static int shown, in_use;
static char why_txt[160];

/* layout (pixels) */
static int hdr_h, log_y, sep_y, con_x, con_y;

/* ------------------------------------------------------------------ pixels */
static void fill(int x, int y, int w, int h, uint32_t c)
{
    if (x < 0) { w += x; x = 0; }
    if (y < 0) { h += y; y = 0; }
    if (x + w > vga_w) w = vga_w - x;
    if (y + h > vga_h) h = vga_h - y;
    if (w <= 0 || h <= 0) return;
    uint32_t *bb = vga_backbuf_rw();
    for (int j = 0; j < h; j++) {
        uint32_t *p = bb + (size_t)(y + j) * (size_t)vga_w + (size_t)x;
        for (int i = 0; i < w; i++) p[i] = c;
    }
}

/* one glyph, scaled by sc (the title is drawn twice as big: retro blocks) */
static void glyph(int x, int y, unsigned c, uint32_t fg, int sc)
{
    const struct font_glyph *g = font_glyph(F, c < 32 || c > 126 ? '?' : c);
    if (!g || !g->w) return;
    const uint8_t *a = F->a + g->off;
    uint32_t *bb = vga_backbuf_rw();
    for (int j = 0; j < g->h * sc; j++) {
        int py = y + g->by * sc + j;
        if ((unsigned)py >= (unsigned)vga_h) continue;
        uint32_t *row = bb + (size_t)py * (size_t)vga_w;
        for (int i = 0; i < g->w * sc; i++) {
            int px = x + g->bx * sc + i, v = a[(j / sc) * g->w + i / sc];
            if (!v || (unsigned)px >= (unsigned)vga_w) continue;
            row[px] = v == 255 ? fg : vga_mix(row[px], fg, v + (v >> 7));
        }
    }
}

static int text(int x, int y, const char *s, uint32_t fg, int sc, int maxx)
{
    for (; *s; s++) {
        if (maxx && x + cw * sc > maxx) break;
        glyph(x, y, (unsigned char)*s, fg, sc);
        x += cw * sc;
    }
    return x;
}

/* ------------------------------------------------------------------ the console grid */
static int cols, rows, cap;                /* cap = rows + RB_SB lines in the ring */
static uint8_t *gch, *gat;                 /* characters, colour index per cell */
static int base, sbn, view;                /* screen row 0 = ring line base; view = lines scrolled back */
static int cx, cy, ccx, ccy = -1;          /* the cursor; where it was drawn */
static uint8_t cur_at = 7;
static uint8_t *rdirty;
static int all_dirty, head_dirty, log_dirty;

static size_t ring_of(int r) { return (size_t)((base + r + cap) % cap) * (size_t)cols; }

static void row_clear(int r, int from, int to)
{
    size_t o = ring_of(r);
    if (from < 0) from = 0;
    if (to > cols) to = cols;
    for (int i = from; i < to; i++) { gch[o + i] = ' '; gat[o + i] = 7; }
    rdirty[r] = 1;
}

static void scroll_up(void)
{
    base = (base + 1) % cap;
    if (sbn < RB_SB) sbn++;
    if (view) view = view < sbn ? view + 1 : sbn;
    row_clear(rows - 1, 0, cols);
    all_dirty = 1;
}

static void newline(void) { if (cy == rows - 1) scroll_up(); else cy++; }

static void put(unsigned c)
{
    if (cx >= cols) { cx = 0; newline(); }
    size_t o = ring_of(cy) + (size_t)cx;
    gch[o] = (uint8_t)c;
    gat[o] = cur_at;
    rdirty[cy] = 1;
    cx++;
}

/* the escape parser */
static int es, np, prm[4], priv, utf_skip;

static void sgr(void)
{
    for (int i = 0; i < (np ? np : 1); i++) {
        int p = np ? prm[i] : 0;
        if (p == 0 || p == 39) cur_at = 7;
        else if (p >= 30 && p <= 37) cur_at = (uint8_t)(p - 30 + (cur_at & 8));
        else if (p >= 90 && p <= 97) cur_at = (uint8_t)(p - 90 + 8);
        else if (p == 1 && cur_at < 8) cur_at = (uint8_t)(cur_at + 8);
        else if (p == 22 && cur_at >= 8) cur_at = (uint8_t)(cur_at - 8);
    }
}

static struct tty *tt;
static void csi(char f)
{
    int a = np && prm[0] > 0 ? prm[0] : 1, b = np > 1 && prm[1] > 0 ? prm[1] : 1;
    int oy = cy;
    if (priv) return;                       /* ?2004h and friends */
    switch (f) {
    case 'A': cy -= a; break;
    case 'B': cy += a; break;
    case 'C': cx += a; break;
    case 'D': cx -= a; break;
    case 'G': cx = a - 1; break;
    case 'H': case 'f': cy = a - 1; cx = b - 1; break;
    case 'J': {
        int m = np ? prm[0] : 0;
        if (m == 0) { row_clear(cy, cx, cols); for (int r = cy + 1; r < rows; r++) row_clear(r, 0, cols); }
        else if (m == 1) { for (int r = 0; r < cy; r++) row_clear(r, 0, cols); row_clear(cy, 0, cx + 1); }
        else for (int r = 0; r < rows; r++) row_clear(r, 0, cols);
        break;
    }
    case 'K': {
        int m = np ? prm[0] : 0;
        row_clear(cy, m == 0 ? cx : 0, m == 1 ? cx + 1 : cols);
        break;
    }
    case 'm': sgr(); break;
    case 'n':
        if (np && prm[0] == 6 && tt) {
            char r[24];
            int k = ksnprintf(r, sizeof r, "\033[%d;%dR", cy + 1, cx + 1);
            tty_input(tt, r, k);
        }
        break;
    }
    if (cy < 0) cy = 0;
    if (cy >= rows) cy = rows - 1;
    if (cx < 0) cx = 0;
    if (cx > cols - 1 && f != 'm') cx = cols - 1;
    if (cy != oy) rdirty[oy] = 1;
    rdirty[cy] = 1;
}

static void con_write(const char *s, int n)
{
    if (!gch) return;
    for (int i = 0; i < n; i++) {
        unsigned c = (unsigned char)s[i];
        if (utf_skip) { if ((c & 0xC0) == 0x80) { if (!--utf_skip) put('?'); continue; } utf_skip = 0; }
        switch (es) {
        case 1:                                     /* after ESC */
            if (c == '[') { es = 2; np = 0; priv = 0; prm[0] = prm[1] = prm[2] = prm[3] = 0; }
            else if (c == ']') es = 3;
            else es = 0;
            continue;
        case 2:                                     /* CSI */
            if (c >= '0' && c <= '9') { if (!np) np = 1; if (prm[np - 1] < 10000) prm[np - 1] = prm[np - 1] * 10 + (int)(c - '0'); }
            else if (c == ';') { if (!np) np = 1; if (np < 4) prm[np++] = 0; }
            else if (c == '?' || c == '>' || c == '=') priv = 1;
            else if (c >= '@' && c <= '~') { es = 0; csi((char)c); }
            continue;
        case 3:                                     /* OSC: to BEL or ESC \ */
            if (c == 7) es = 0;
            else if (c == 27) es = 1;
            continue;
        }
        if (c == 27) { es = 1; continue; }
        if (c == '\n') { rdirty[cy] = 1; newline(); continue; }
        if (c == '\r') { cx = 0; rdirty[cy] = 1; continue; }
        if (c == '\b') { if (cx > 0) cx--; rdirty[cy] = 1; continue; }
        if (c == '\t') { do put(' '); while (cx % 8 && cx < cols); continue; }
        if (c < 32 || c == 127) continue;
        if (c >= 0x80) {                            /* UTF-8: one '?' per character */
            if ((c & 0xE0) == 0xC0) utf_skip = 1;
            else if ((c & 0xF0) == 0xE0) utf_skip = 2;
            else if ((c & 0xF8) == 0xF0) utf_skip = 3;
            else put('?');
            continue;
        }
        put(c);
    }
    if (view) { view = 0; all_dirty = 1; }          /* new output: back to the bottom */
}

static void con_puts(const char *s) { con_write(s, (int)strlen(s)); }

__attribute__((format(printf, 1, 2)))
static void con_printf(const char *fmt, ...)
{
    char b[256];
    __builtin_va_list ap;
    __builtin_va_start(ap, fmt);
    int n = kvsnprintf(b, sizeof b, fmt, ap);
    __builtin_va_end(ap);
    if (n > (int)sizeof b - 1) n = (int)sizeof b - 1;
    con_write(b, n);
}

/* ------------------------------------------------------------------ the log tail */
static char logl[LOGN][200];
static uint8_t loglv[LOGN];
static int logn;
static uint32_t logcur;

static int log_poll(void)
{
    struct klog_rec r;
    char t[200];
    int got = 0;
    while (dmesg_read(&logcur, &r, t, sizeof t)) {
        if (logn == LOGN) { memmove(logl[0], logl[1], sizeof logl[0] * (LOGN - 1)); memmove(loglv, loglv + 1, LOGN - 1); logn--; }
        strlcpy(logl[logn], t, sizeof logl[0]);
        loglv[logn++] = r.level;
        got = 1;
    }
    return got;
}

extern int desk_stand_in;         /* deskmod.h */
/* ------------------------------------------------------------------ drawing */
static void draw_head(void)
{
    fill(0, 0, vga_w, hdr_h, C_HEAD);
    for (int i = 0; i < 4; i++) fill(0, hdr_h - 4 + i, vga_w, 1, vga_mix(C_ACCENT, C_GLOW, i * 64));
    int y = 24;
    fill(PAD, y + 4, 6, lh * 2 - 8, C_GLOW);
    int rec = kdisp_in_recovery();               /* the Terminal of the Recovery screen */
    text(PAD + 22, y, rec ? "Terminal" : "The desktop is not running", C_TEXT, 2, vga_w - PAD);
    const char *tag = rec ? "DeviOS Recovery" : "DeviOS rescue";
    text(vga_w - PAD - (int)strlen(tag) * cw, y + lh / 2, tag, C_DIM, 1, 0);
    y += lh * 2 + 6;
    text(PAD + 22, y, why_txt[0] ? why_txt : "The kernel's rescue screen has the display.", C_DIM, 1, vga_w - PAD);
    y += lh;
    text(PAD + 22, y, rec ? "Type help for the commands." : devwm_live() ? "Ctrl+Alt+Shift+T gives the desktop back.  Type help for the rescue commands."
                                    : desk_stand_in ? "Type help for the rescue commands."      /* no desktop.ko, or the installer */
                                    : "The desktop restarts by itself when it can.  Type help for the rescue commands.",
         C_TEXT, 1, vga_w - PAD);
}

static void draw_log(void)
{
    fill(0, hdr_h, vga_w, sep_y - hdr_h, C_BG);
    fill(PAD - 12, log_y - 8, vga_w - 2 * PAD + 24, sep_y - log_y - 4, C_PANEL);
    text(PAD, log_y, "Kernel log (the last lines)", C_ACCENT, 1, 0);
    for (int i = 0; i < logn; i++) {
        uint32_t c = loglv[i] <= KLOG_ERR ? C_ERR : loglv[i] == KLOG_WARN ? C_WARN : C_DIM;
        text(PAD, log_y + lh * (i + 1), logl[i], c, 1, vga_w - PAD);
    }
}

static void draw_row(int r)
{
    int y = con_y + r * lh;
    fill(con_x, y, cols * cw, lh, C_BG);
    size_t o = (size_t)((base - view + r + 2 * cap) % cap) * (size_t)cols;
    for (int i = 0; i < cols; i++) {
        uint8_t c = gch[o + i];
        int cur = !view && r == cy && i == cx;
        if (cur) fill(con_x + i * cw, y + 1, cw, lh - 2, C_CURSOR);
        if (c != ' ') glyph(con_x + i * cw, y, c, cur ? C_BG : ansi[gat[o + i] & 15], 1);
    }
    if (!view && r == cy && cx >= cols) fill(con_x + (cols - 1) * cw + cw - 2, y + 1, 2, lh - 2, C_CURSOR);
}

/* the scrollback bar on the right while scrolled back */
static void draw_view_mark(void)
{
    int x = con_x + cols * cw + 6;
    fill(x, con_y, 4, rows * lh, C_BG);
    if (!view) return;
    int h = rows * lh, bh = h * rows / (rows + sbn), by = (h - bh) * (sbn - view) / (sbn ? sbn : 1);
    fill(x, con_y + by, 4, bh, C_ACCENT);
}

static void present(int y0, int y1)
{
    if (y1 <= y0) return;
    int frame = vga_present_begin();
    vga_present_rect(0, y0, vga_w, y1 - y0);
    kcursor_after_present(0, y0, vga_w, y1 - y0);
    if (frame) vga_present_end();
}

static void draw_all(void)
{
    fill(0, 0, vga_w, vga_h, C_BG);
    draw_head();
    draw_log();
    fill(PAD - 12, sep_y, vga_w - 2 * PAD + 24, 1, C_HEAD);
    text(PAD, sep_y + 8, "Rescue shell", C_ACCENT, 1, 0);
    for (int r = 0; r < rows; r++) draw_row(r);
    draw_view_mark();
    all_dirty = head_dirty = log_dirty = 0;
    memset(rdirty, 0, (size_t)rows);
    ccx = cx; ccy = cy;
}

static void draw_dirty(int may_present)
{
    int y0 = vga_h, y1 = 0;
    if (all_dirty) { draw_all(); if (may_present) present(0, vga_h); return; }
    if (head_dirty) { draw_head(); y0 = 0; y1 = hdr_h; head_dirty = 0; }
    if (log_dirty) { draw_log(); y0 = KMIN(y0, hdr_h); y1 = KMAX(y1, sep_y); log_dirty = 0; }
    if (ccy >= 0 && ccy < rows && (ccx != cx || ccy != cy)) rdirty[ccy] = 1;
    for (int r = 0; r < rows; r++) {
        if (!rdirty[r]) continue;
        rdirty[r] = 0;
        draw_row(r);
        y0 = KMIN(y0, con_y + r * lh);
        y1 = KMAX(y1, con_y + (r + 1) * lh);
    }
    ccx = cx; ccy = cy;
    if (may_present) present(y0, y1);
}

/* ------------------------------------------------------------------ the shell */
static int sh_pid, sh_try, builtin, sh_quiet;
static uint64_t sh_t0;
static char sh_path[32];
static char lbuf[LINE_MAX_B];
static int llen;

static const char *const shells[][2] = { { SHELLS_DVSH, "-dvsh" }, { "/bin/bash", "-bash" } };
enum { NSHELLS = sizeof shells / sizeof shells[0] };

static void builtin_prompt(void) { con_puts("\033[95mrescue>\033[0m "); }

static void go_builtin(const char *why)
{
    builtin = 1;
    klog(KLOG_WARN, "rescue: built-in commands (%s)", why);
    con_printf("\033[93mNo shell could start (%s).\033[0m\r\nThese are the kernel's own rescue commands; type help.\r\n", why);
    llen = 0;
    builtin_prompt();
}

static void sh_start(void)
{
    if (kcmdline_has("rescue.builtin")) { go_builtin("rescue.builtin is on the command line"); return; }
    if (!tt) {
        tt = tty_pty_open(0);
        if (!tt) { go_builtin("no pseudo-terminal"); return; }
        tty_set_winsize(tt, rows, cols);
    }
    while (sh_try < NSHELLS) {
        char tp[32];
        tty_path(tt, tp, sizeof tp);
        char shenv[48];
        ksnprintf(shenv, sizeof shenv, "SHELL=%s", shells[sh_try][0]);
        char *argv[] = { (char *)shells[sh_try][1], 0 };
        char *envp[] = { "TERM=vt100", "HOME=/home/user", "USER=user", "LOGNAME=user", shenv,
                         "PATH=/bin:/usr/bin:/sbin:/usr/sbin", "LANG=C", 0 };
        int pid = proc_spawn_on_tty(shells[sh_try][0], argv, envp, tp, "/home/user");
        if (pid > 0) {
            sh_pid = pid;
            sh_t0 = clock_ms();
            strlcpy(sh_path, shells[sh_try][0], sizeof sh_path);
            klog(KLOG_INFO, "term: rescue terminal pid %d (shell %s)", pid, sh_path);
            return;
        }
        con_printf("\033[93m%s would not start: %s.\033[0m\r\n", shells[sh_try][0], kstrerror(pid));
        sh_try++;
    }
    go_builtin("dvsh and bash would not start");
}

static void sh_poll(void)
{
    char buf[2048];
    int n, total = 0;
    if (tt) while (total < 64 * 1024 && (n = tty_master_read(tt, buf, sizeof buf)) > 0) { con_write(buf, n); total += n; }
    int st = 0;
    if (sh_pid <= 0 || proc_exit_status(sh_pid, &st) != 1) return;
    proc_reap(sh_pid);
    if (tt) while ((n = tty_master_read(tt, buf, sizeof buf)) > 0) con_write(buf, n);
    int sig = st & 0x7F, code = (st >> 8) & 0xFF;
    klog(KLOG_INFO, "rescue: shell ended (status %d)", sig ? 128 + sig : code);
    sh_pid = 0;
    if (clock_ms() - sh_t0 < QUICK_MS && (sig || code == 126 || code == 127)) {
        con_printf("\033[93m%s did not run (%s %d).\033[0m\r\n", sh_path, sig ? "signal" : "status", sig ? sig : code);
        sh_try++;
        sh_start();
        return;
    }
    con_puts("\r\n[the shell ended]\r\n");
    if ((devwm_live() || kdisp_in_recovery()) && shown) { in_use = 0; kdisp_rescue_done(); }
    sh_quiet = 1;                            /* a new one on the next key */
}

/* ---- the kernel's own commands (no shell could run) */
static void cmd_ls(const char *p)
{
    int err = 0;
    vfs_file *d = vfs_open(p && *p ? p : "/", O_RDONLY | O_DIRECTORY, 0, &err);
    if (!d) { con_printf("ls: %s: %s\r\n", p, kstrerror(err)); return; }
    struct vfs_dirent e;
    int col = 0;
    while (vfs_readdir(d, &e) == 1) {
        if (!strcmp(e.name, ".") || !strcmp(e.name, "..")) continue;
        int w = (int)strlen(e.name) + (e.type == VFS_DT_DIR) + 2;
        if (col && col + w > cols) { con_puts("\r\n"); col = 0; }
        con_printf("%s%s%s  ", e.type == VFS_DT_DIR ? "\033[95m" : "", e.name, e.type == VFS_DT_DIR ? "/\033[0m" : "");
        col += w;
    }
    vfs_close(d);
    con_puts("\r\n");
}

static void cmd_cat(const char *p)
{
    void *d = 0;
    size_t n = 0;
    int e = vfs_read_all(p, &d, &n, 256 * 1024);
    if (e) { con_printf("cat: %s: %s\r\n", p, kstrerror(e)); return; }
    char *s = d;
    for (size_t i = 0; i < n; i++) {
        if (s[i] == '\n') con_puts("\r\n");
        else con_write(&s[i], 1);
    }
    if (n && s[n - 1] != '\n') con_puts("\r\n");
    kmfree(d);
}

static void cmd_dmesg(int want)
{
    struct klog_rec r;
    char t[200];
    uint32_t c = 0;
    int total = 0;
    while (dmesg_read(&c, &r, t, sizeof t)) total++;
    if (want <= 0) want = rows - 2;
    c = 0;
    for (int i = 0; dmesg_read(&c, &r, t, sizeof t); i++)
        if (i >= total - want) con_printf("[%5u.%03u] %s\r\n", r.ts_ms / 1000, r.ts_ms % 1000, t);
}

static void cmd_ps(void)
{
    static struct proc_info pi[96];
    int n = proc_list(pi, 96);
    con_puts("  PID  PPID S NAME\r\n");
    for (int i = 0; i < n; i++) con_printf("%5d %5d %c %s\r\n", pi[i].pid, pi[i].ppid, pi[i].state, pi[i].name);
}

static void builtin_run(char *l)
{
    while (*l == ' ') l++;
    char *arg = l;
    while (*arg && *arg != ' ') arg++;
    if (*arg) *arg++ = 0;
    while (*arg == ' ') arg++;
    char *e = arg + strlen(arg);
    while (e > arg && e[-1] == ' ') *--e = 0;
    if (!*l) return;
    klog(KLOG_INFO, "rescue: command %s", l);
    if (!strcmp(l, "help"))
        con_puts("help            this list\r\n"
                 "ls [DIR]        the files in DIR\r\n"
                 "cat FILE        show a file\r\n"
                 "dmesg [N]       the last N lines of the kernel log\r\n"
                 "ps              the processes\r\n"
                 "kill PID        end a process\r\n"
                 "desktop         start the desktop (dv-compositor) again\r\n"
                 "sh              try dvsh and bash again\r\n"
                 "clear           clear the screen\r\n"
                 "reboot          restart the computer\r\n"
                 "poweroff        turn the computer off\r\n");
    else if (!strcmp(l, "ls")) cmd_ls(arg);
    else if (!strcmp(l, "cat")) { if (*arg) cmd_cat(arg); else con_puts("cat: which file?\r\n"); }
    else if (!strcmp(l, "dmesg")) cmd_dmesg((int)kstrtol(arg, 0, 10));
    else if (!strcmp(l, "ps")) cmd_ps();
    else if (!strcmp(l, "kill")) {
        int pid = (int)kstrtol(arg, 0, 10), r = pid > 1 ? proc_kill(pid, 9) : -EINVAL;
        if (r < 0) con_printf("kill: %s: %s\r\n", arg, kstrerror(r));
    }
    else if (!strcmp(l, "desktop")) { con_puts("Starting the desktop again.\r\n"); kdisp_desktop_restart(); }
    else if (!strcmp(l, "sh")) { builtin = 0; sh_try = 0; sh_start(); return; }
    else if (!strcmp(l, "clear")) con_puts("\033[H\033[2J");
    else if (!strcmp(l, "reboot")) { con_puts("Restarting.\r\n"); power_request(1); }
    else if (!strcmp(l, "poweroff")) { con_puts("Powering off.\r\n"); power_request(0); }
    else con_printf("%s: not a rescue command (type help)\r\n", l);
}

static void builtin_key(const struct input_key *k)
{
    uint32_t c = k->ch;
    if ((k->mods & MOD_CTRL) && (c == 'c' || c == 'C')) { con_puts("^C\r\n"); llen = 0; builtin_prompt(); return; }
    if ((k->mods & MOD_CTRL) && (c == 'l' || c == 'L')) { con_puts("\033[H\033[2J"); builtin_prompt(); con_write(lbuf, llen); return; }
    if (k->code == KEY_ENTER || k->code == KEY_KPENTER) {
        con_puts("\r\n");
        lbuf[llen] = 0;
        llen = 0;
        builtin_run(lbuf);
        if (builtin) builtin_prompt();
        return;
    }
    if (c == 8 || k->code == KEY_BACKSPACE) { if (llen) { llen--; con_puts("\b \b"); } return; }
    if (c >= 32 && c < 127 && !(k->mods & MOD_CTRL) && llen < LINE_MAX_B - 1) { lbuf[llen++] = (char)c; con_write((char *)&lbuf[llen - 1], 1); }
}

/* keys to the shell, the way xterm sends them */
static void shell_key(const struct input_key *k)
{
    static const struct { uint16_t code; const char *s; } seq[] = {
        { KEY_UP, "\033[A" }, { KEY_DOWN, "\033[B" }, { KEY_RIGHT, "\033[C" }, { KEY_LEFT, "\033[D" },
        { KEY_HOME, "\033[H" }, { KEY_END, "\033[F" }, { KEY_DELETE, "\033[3~" }, { KEY_INSERT, "\033[2~" },
        { KEY_PAGEUP, "\033[5~" }, { KEY_PAGEDOWN, "\033[6~" },
    };
    if (sh_quiet) { sh_quiet = 0; sh_try = 0; con_puts("\r\n"); sh_start(); return; }
    if (!tt || sh_pid <= 0) return;
    for (unsigned i = 0; i < sizeof seq / sizeof seq[0]; i++)
        if (seq[i].code == k->code) { tty_input(tt, seq[i].s, (int)strlen(seq[i].s)); return; }
    char b[2];
    uint32_t c = k->ch;
    if (k->code == KEY_ENTER || k->code == KEY_KPENTER) c = '\r';
    else if (k->code == KEY_BACKSPACE) c = 0x7F;
    else if ((k->mods & MOD_CTRL) && c >= '@' && c < 0x7F) c &= 0x1F;
    if (!c || c > 0x7F) return;
    int n = 0;
    if ((k->mods & MOD_LALT) && !(k->mods & MOD_CTRL)) b[n++] = 27;
    b[n++] = (char)c;
    tty_input(tt, b, n);
}

static void scroll_view(int d)
{
    int v = view + d;
    if (v < 0) v = 0;
    if (v > sbn) v = sbn;
    if (v != view) { view = v; all_dirty = 1; }
}

/* ------------------------------------------------------------------ the interface (rescueops.h) */
static void r_input(const struct input_event *ev)
{
    if (!shown || !gch) return;
    if (ev->type == INPUT_MOUSE) {
        if (ev->mouse.wheel) scroll_view(ev->mouse.wheel * 3);
        return;
    }
    const struct input_key *k = &ev->key;
    if (!k->down) return;
    if ((k->mods & MOD_SHIFT) && (k->code == KEY_PAGEUP || k->code == KEY_PAGEDOWN)) {
        scroll_view(k->code == KEY_PAGEUP ? rows / 2 : -(rows / 2));
        return;
    }
    if (install_active()) return;            /* installer mode: the screen only */
    in_use = 1;
    if (view) { view = 0; all_dirty = 1; }
    if (builtin) builtin_key(k);
    else shell_key(k);
}

static int r_in_use(void) { return shown && in_use; }

static void r_message(const char *why)
{
    strlcpy(why_txt, why ? why : "", sizeof why_txt);
    head_dirty = 1;
}

static void r_show(int on, const char *why)
{
    if (on && why && *why) r_message(why);
    if (on == shown) return;
    shown = on;
    if (on) {
        klog(KLOG_WARN, "rescue: shown (%s)", why && *why ? why : why_txt[0] ? why_txt : "asked for");
        in_use = 0;
        all_dirty = 1;
        log_poll();
        if (!install_active() && !builtin && sh_pid <= 0 && !sh_quiet) sh_start();
    } else {
        klog(KLOG_INFO, "rescue: hidden");
        in_use = 0;
    }
}

/* kdisp.c's loop: the shell's output (also while hidden), the log, the screen */
static void r_tick(int may_present)
{
    sh_poll();
    if (!shown) return;
    if (log_poll()) log_dirty = 1;
    draw_dirty(may_present);
}

/* everything again (the screen came back from the intro or a full-screen status) */
static void r_redraw(void) { all_dirty = 1; }

static int r_init(void)
{
    const struct font_glyph *g = font_glyph(F, 'M');
    cw = g ? g->adv : 9;
    lh = F->line_h;
    hdr_h = 24 + lh * 2 + 6 + lh * 2 + 18;
    log_y = hdr_h + 20;
    sep_y = log_y + lh * (LOGN + 1) + 12;
    con_x = PAD;
    con_y = sep_y + lh + 14;
    cols = (vga_w - 2 * PAD - 12) / cw;
    rows = (vga_h - con_y - 16) / lh;
    if (cols < 20) cols = 20;
    if (rows < 4) rows = 4;
    cap = rows + RB_SB;
    gch = kmalloc((size_t)cap * (size_t)cols);
    gat = kmalloc((size_t)cap * (size_t)cols);
    rdirty = kzalloc((size_t)rows);
    if (!gch || !gat || !rdirty) { klog(KLOG_ERR, "rescue: no memory for the console"); kmfree(gch); kmfree(gat); gch = gat = 0; return -ENOMEM; }
    memset(gch, ' ', (size_t)cap * (size_t)cols);
    memset(gat, 7, (size_t)cap * (size_t)cols);
    klog(KLOG_INFO, "rescue: console %dx%d", cols, rows);
    return 0;
}

static const struct rescue_ops r_ops = {
    .size = sizeof (struct rescue_ops),
    .init = r_init, .show = r_show, .in_use = r_in_use, .message = r_message,
    .input = r_input, .tick = r_tick, .redraw = r_redraw,
};
static int rescue_mod_init(struct module *self) { return rescue_ops_register(self, &r_ops); }

MOD_INFO_BEGIN("rescue", "1.0", "the text screen with a shell when there is no desktop")
    .init = rescue_mod_init,
    .flags = MOD_F_STAYS,
MOD_INFO_END
