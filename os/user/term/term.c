/* term.c -- the Terminal: one source, two programs.
 *
 *  - dv-term (ring 3, -DUI_BACKEND_WAYLAND, mk/term.mk; app-terminal): the
 *    Terminal.  A ui.h canvas over a pseudo-terminal from /dev/ptmx; the shell
 *    (shells_pick(): normally bash; if it cannot start, or ends within 3 s with
 *    status 126/127 or by a signal, the built-in shell /bin/dvsh takes over with
 *    one line saying so) runs as a login shell and session leader on
 *    /dev/pts/N, started with fork + setsid + TIOCSCTTY + execve.
 *  - the kernel's copy (mk/kernel.mk): the Rescue Terminal only
 *    (Ctrl+Alt+Shift+T, wm.c, before any grab; and the "terminal" app's
 *    built-in fallback when dv-term is not there).  It runs /bin/dvsh (the
 *    ring-3 dvsh) and falls back to /bin/bash, so either package can be
 *    broken and the other still gives a shell.
 *
 * Output is drained from the pty into the emulator (term_vt.c,
 * xterm-256color) and the grid is painted with the mono font.  Keys are
 * encoded the way xterm does; Shift+PgUp/PgDn and the wheel scroll back; a
 * drag selects (double click: word, triple: line) and copies;
 * Ctrl+Shift+C/V copy and paste (bracketed when the program asked); right
 * click opens Copy/Paste/Clear scrollback.  The window closes when the shell
 * exits (Ctrl-D).
 *
 * Command line (debug.h kcmdline):
 *   apps.autostart=terminal[,editor,settings]   open these after boot
 *   apps.autorun=<rest of the line>             typed into the first
 *       Terminal at its first prompt; "term: autorun done" once the shell
 *       is back at the prompt with the output on screen.
 *   term.shell=/path                            the shell to start (tests;
 *       else /etc/deviance/shell's first word, else /bin/bash)
 * dv-term [-e COMMAND]: runs `dvsh -c COMMAND` and keeps the window open.
 *
 * Markers: "term: open /dev/pts/N CxR pid P", "term: resize CxR",
 * "term: wheel <dy> view <lines back>", "term: exit <status>",
 * "term: bell", "term: ready pid P" (the first prompt), "term: fg <pgid>"
 * (the foreground job changed), "term: autorun typed", "term: autorun done",
 * "term: shell <path> pid P", "term: shell fallback (<reason>) pid P",
 * "term: rescue terminal pid P". */
#include "r3apps.h"
#include "ui.h"
#include "term_vt.h"
#include "font.h"
#include "sound.h"
#include "debug.h"
#include "clock.h"
#include "vfs.h"
#include "shells.h"
#ifdef UI_BACKEND_WAYLAND
#include "dvsys.h"
#else
#include "handover.h"      /* the Terminals across a core swap */
#endif

#define KABS_I(a) ((a) < 0 ? -(a) : (a))
#define T_PAD    6
#define T_TIMER  1
#define T_SB     2000            /* scrollback lines */
#define T_FG     0xDEF4F2u
#define T_BG     0x0B1C1Bu
#define T_CURSOR 0x5CDDD0u
#define T_SEL    0x1F6E6Bu

#define CMD_COPY   1
#define CMD_PASTE  2
#define CMD_CLEAR  3
#define CMD_RESET  4

#define TM_SHELL   0             /* the owner's shell (bash) */
#define TM_RESCUE  1             /* the Rescue Terminal: always the built-in shell */
#define TM_CMD     2             /* dvsh -c <command>, kept open when it ends */

/* the 16 colours: DeviOS's own purple-leaning set */
static const uint32_t t_pal[16] = {
    0x1C2E2D, 0xE0587A, 0x5CC98A, 0xE6BE60, 0x6E8EEA, 0xB06DE0, 0x56C0D4, 0xC5DFDD,
    0x577C79, 0xFF819E, 0x88E6B0, 0xF6DA8C, 0x98B2FF, 0xD69EFF, 0x8AE2EE, 0xFFFFFF };

struct term {
    ui_window *win;
    ui_widget *cv;
    struct vt *vt;
#ifdef UI_BACKEND_WAYLAND
    int mfd;                     /* /dev/ptmx */
    char ptsname[32];
#else
    struct tty *tty;
#endif
    int pid, exited, keep_open;
    int cw, chh, rows, cols;
    int view;                    /* lines scrolled back (0 = live) */
    int sel, selecting;          /* a selection exists / is being dragged */
    int ax, ay, bx, by;          /* anchor and end cell, view coordinates (y < 0: scrollback) */
    int sel_mode;                /* 1 chars, 2 words, 3 lines */
    int autorun;                 /* 0 none, 1 waiting for the prompt, 2 typed, 3 done */
    uint32_t ar_gen;
    char *ar_cmd;
    int mouse_down;
    int fg;                      /* the foreground process group last seen */
    int ready;                   /* the shell reached its first prompt */
    struct vt_cell *shd;         /* t_damage: the screen's cells as the window was last told to show them */
    int shd_r, shd_c, shd_ok;
    int pcx, pcy, pcur;          /* ... and the cursor: its cell, shown */
};

int apps_autorun_done;
static int term_count;

/* the open Terminals (oldest first), and the text of the ones
 * a core swap brought over, which the next Terminals opened take in order */
#define T_MAXREG 16
static struct term *t_reg[T_MAXREG];
struct t_saved { char cwd[128]; char *text; int len; };
static struct t_saved t_sv[T_MAXREG];
static int t_sv_n, t_sv_next;

/* each Terminal's shell, in a table beside struct term so that a live patch
 * leaves its layout alone.  A Terminal opened before the patch has no row: it counts as
 * a shell Terminal that never falls back. */
struct t_shx { struct term *t; int mode, fell_back; uint64_t t0; char shell[96]; };
#define T_SHX_MAX 32
static struct t_shx t_shx_tab[T_SHX_MAX];
static struct t_shx t_shx_none;
static struct t_shx *t_x(struct term *t)
{
    for (int i = 0; i < T_SHX_MAX; i++) if (t_shx_tab[i].t == t) return &t_shx_tab[i];
    memset(&t_shx_none, 0, sizeof t_shx_none);
    t_shx_none.fell_back = 1;
    strlcpy(t_shx_none.shell, "/bin/sh", sizeof t_shx_none.shell);
    return &t_shx_none;
}
static struct t_shx *t_x_new(struct term *t, int mode)
{
    for (int i = 0; i < T_SHX_MAX; i++)
        if (!t_shx_tab[i].t || t_shx_tab[i].t == t) {
            memset(&t_shx_tab[i], 0, sizeof t_shx_tab[i]);
            t_shx_tab[i].t = t;
            t_shx_tab[i].mode = mode;
            return &t_shx_tab[i];
        }
    struct t_shx *x = t_x(t);
    x->mode = mode;
    return x;
}

/* --------------------------------------------------------------- colours */
static uint32_t t_col(uint32_t c, int fg)
{
    if (c == VT_COL_DEFAULT) return fg ? T_FG : T_BG;
    if (c & VT_COL_RGB) return c & 0xFFFFFF;
    if (c < 16) return t_pal[c];
    if (c < 232) {
        static const uint8_t lv[6] = { 0, 95, 135, 175, 215, 255 };
        c -= 16;
        return (uint32_t)lv[c / 36] << 16 | (uint32_t)lv[c / 6 % 6] << 8 | lv[c % 6];
    }
    uint32_t g = 8 + (c - 232) * 10;
    return g << 16 | g << 8 | g;
}
static uint32_t t_mix(uint32_t a, uint32_t b)   /* halfway */
{
    return ((a >> 1) & 0x7F7F7F) + ((b >> 1) & 0x7F7F7F);
}

/* ------------------------------------------------------- the pty backend the kernel's tty.c
 * calls, or /dev/ptmx and Linux calls */
#ifdef UI_BACKEND_WAYLAND
#define NR_ioctl 16
#define NR_dup2 33
#define NR_fork 57
#define NR_execve 59
#define NR_exit 60
#define NR_wait4 61
#define NR_kill 62
#define NR_chdir 80
#define NR_setsid 112
#define T_TIOCGPTN  0x80045430u
#define T_TIOCSPTLCK 0x40045431u
#define T_TIOCSCTTY 0x540Eu
#define T_TIOCGPGRP 0x540Fu
#define T_TIOCSPGRP 0x5410u
#define T_PTMX_IDLE 0x800854E0u
static long t_ioctl(int fd, unsigned long req, void *arg) { return dv_syscall(NR_ioctl, fd, (long)req, (long)arg, 0, 0, 0); }
static int t_pty_open(struct term *t)
{
    t->mfd = dv_open("/dev/ptmx", 02 | DV_O_NONBLOCK | DV_O_CLOEXEC, 0);     /* O_RDWR */
    if (t->mfd < 0) return t->mfd;
    int n = 0, lk = 0;
    t_ioctl(t->mfd, T_TIOCSPTLCK, &lk);
    if (t_ioctl(t->mfd, T_TIOCGPTN, &n) < 0) { dv_close(t->mfd); t->mfd = -1; return -ENOTTY; }
    ksnprintf(t->ptsname, sizeof t->ptsname, "/dev/pts/%d", n);
    return 0;
}
static void t_tty_input(struct term *t, const char *s, int n) { if (t->mfd >= 0) dv_write(t->mfd, s, (size_t)n); }
static int t_master_read(struct term *t, char *buf, int n)
{
    long r = t->mfd >= 0 ? dv_read(t->mfd, buf, (size_t)n) : 0;
    return r > 0 ? (int)r : 0;
}
static void t_set_winsize(struct term *t, int rows, int cols)
{
    struct tty_winsize ws = { (uint16_t)rows, (uint16_t)cols, 0, 0 };
    if (t->mfd >= 0) t_ioctl(t->mfd, 0x5414, &ws);       /* TIOCSWINSZ */
}
static int t_reader_idle(struct term *t, uint32_t *gen)
{
    uint64_t v = 0;
    if (t->mfd < 0 || t_ioctl(t->mfd, T_PTMX_IDLE, &v) < 0) return 0;
    if (gen) *gen = (uint32_t)(v >> 1);
    return (int)(v & 1);
}
static int t_fg_pgrp(struct term *t)
{
    int pg = 0;
    if (t->mfd >= 0) t_ioctl(t->mfd, T_TIOCGPGRP, &pg);
    return pg;
}
static void t_path(struct term *t, char *buf, size_t cap) { strlcpy(buf, t->ptsname, cap); }
static void t_master_close(struct term *t)
{
    if (t->mfd >= 0) dv_close(t->mfd);
    t->mfd = -1;
}
/* the shell: a session leader with the pty as its controlling terminal */
static int t_spawn_on_tty(struct term *t, const char *path, char *const argv[], char *const envp[], const char *cwd)
{
    long pid = dv_syscall(NR_fork, 0, 0, 0, 0, 0, 0);
    if (pid) return (int)pid;
    dv_syscall(NR_setsid, 0, 0, 0, 0, 0, 0);
    int fd = dv_open(t->ptsname, 02, 0);
    if (fd < 0) dv_syscall(NR_exit, 126, 0, 0, 0, 0, 0);
    t_ioctl(fd, T_TIOCSCTTY, 0);
    for (int i = 0; i < 3; i++) if (fd != i) dv_syscall(NR_dup2, fd, i, 0, 0, 0, 0);
    if (fd > 2) dv_close(fd);
    int me = dv_getpid();
    t_ioctl(0, T_TIOCSPGRP, &me);
    if (cwd) dv_syscall(NR_chdir, (long)cwd, 0, 0, 0, 0, 0);
    long e = dv_syscall(NR_execve, (long)path, (long)argv, (long)envp, 0, 0, 0);
    dv_syscall(NR_exit, e == -ENOENT ? 127 : 126, 0, 0, 0, 0, 0);
    return -1;
}
/* 1 and its wait status once the shell ended (reaped) */
static int t_child_done(struct term *t, int pid, int *st)
{
    (void)t;
    int w = 0;
    long r = dv_syscall(NR_wait4, pid, (long)&w, 1 /* WNOHANG */, 0, 0, 0);
    if (r == pid) { *st = w; return 1; }
    if (r < 0) { *st = 0; return 1; }                  /* not ours any more */
    return 0;
}
static void t_child_forget(int pid) { if (pid > 0) dv_kill(-pid, 1 /* SIGHUP */); }
#else
static int t_pty_open(struct term *t) { t->tty = tty_pty_open(0); return t->tty ? 0 : -ENOMEM; }
static void t_tty_input(struct term *t, const char *s, int n) { tty_input(t->tty, s, n); }
static int t_master_read(struct term *t, char *buf, int n) { return tty_master_read(t->tty, buf, n); }
static void t_set_winsize(struct term *t, int rows, int cols) { tty_set_winsize(t->tty, rows, cols); }
static int t_reader_idle(struct term *t, uint32_t *gen) { return tty_reader_idle(t->tty, gen); }
static int t_fg_pgrp(struct term *t) { return tty_fg_pgrp(t->tty); }
static void t_path(struct term *t, char *buf, size_t cap) { tty_path(t->tty, buf, cap); }
static void t_master_close(struct term *t) { tty_master_close(t->tty); }
static int t_spawn_on_tty(struct term *t, const char *path, char *const argv[], char *const envp[], const char *cwd)
{
    char tp[32];
    tty_path(t->tty, tp, sizeof tp);
    return proc_spawn_on_tty(path, argv, envp, tp, cwd);
}
static int t_child_done(struct term *t, int pid, int *st)
{
    (void)t;
    if (proc_alive(pid)) return 0;
    *st = 0;
    proc_exit_status(pid, st);
    proc_reap(pid);
    return 1;
}
static void t_child_forget(int pid) { if (pid > 0) proc_reap(pid); }
#endif

/* ------------------------------------------------------------- selection */
static int t_before(int x0, int y0, int x1, int y1) { return y0 < y1 || (y0 == y1 && x0 <= x1); }
static void t_sel_norm(struct term *t, int *x0, int *y0, int *x1, int *y1)
{
    if (t_before(t->ax, t->ay, t->bx, t->by)) { *x0 = t->ax; *y0 = t->ay; *x1 = t->bx; *y1 = t->by; }
    else { *x0 = t->bx; *y0 = t->by; *x1 = t->ax; *y1 = t->ay; }
    if (t->sel_mode == 3) { *x0 = 0; *x1 = t->cols - 1; }
    else if (t->sel_mode == 2) {
        int n;
        const struct vt_cell *c = vt_row(t->vt, *y0, &n);
        uint32_t ch;
        while (c && *x0 > 0 && *x0 - 1 < n && (ch = VT_CH(c[*x0 - 1].ch)) > ' ' && !strchr("\"'()[]{}<>|;&", (int)ch)) (*x0)--;
        c = vt_row(t->vt, *y1, &n);
        while (c && *x1 + 1 < n && (ch = VT_CH(c[*x1 + 1].ch)) > ' ' && !strchr("\"'()[]{}<>|;&", (int)ch)) (*x1)++;
    }
}
static int t_in_sel(struct term *t, int x, int y)
{
    if (!t->sel) return 0;
    int x0, y0, x1, y1;
    t_sel_norm(t, &x0, &y0, &x1, &y1);
    return t_before(x0, y0, x, y) && t_before(x, y, x1, y1);
}
static int t_copy(struct term *t)
{
    if (!t->sel) return 0;
    int x0, y0, x1, y1;
    t_sel_norm(t, &x0, &y0, &x1, &y1);
    int cap = (y1 - y0 + 1) * (t->cols * 4 + 1) + 1;
    char *buf = kmalloc((size_t)cap);
    if (!buf) return 0;
    int n = vt_text(t->vt, x0, y0, x1, y1, buf, cap);
    ui_clipboard_set(buf, (size_t)n);
    klog(KLOG_INFO, "term: copied %d bytes", n);
    kmfree(buf);
    return n;
}

/* ----------------------------------------------------------------- paint */
/* d: what is painted (canvas pixels); only the rows it touches are drawn (t_damage) */
static void t_paint(struct term *t, ui_gc *g, int dx, int dy, int dw, int dh)
{
    const struct font *f = ui_font(UI_FONT_MONO);
    int pw = 0, ph = 0;
    ui_canvas_size(t->cv, &pw, &ph);
    ui_fill(g, dx, dy, dw, dh, UI_HEX(T_BG));
    struct vt *v = t->vt;
    int asc = ui_font_ascent(f);
    int show_cur = (v->modes & VT_M_CURSOR) && !t->exited;
    int cur_r = v->cy + t->view;
    int r0 = t->chh > 0 ? (dy - T_PAD) / t->chh - 1 : 0, r1 = t->chh > 0 ? (dy + dh - T_PAD) / t->chh + 1 : t->rows;
    if (r0 < 0) r0 = 0;
    if (r1 > t->rows) r1 = t->rows;
    for (int r = r0; r < r1; r++) {
        int y = r - t->view, n = 0;
        const struct vt_cell *c = vt_row(v, y, &n);
        int py = T_PAD + r * t->chh;
        for (int x = 0; x < t->cols; x++) {
            uint32_t ch = 0, fgc = VT_COL_DEFAULT, bgc = VT_COL_DEFAULT;
            if (c && x < n) { ch = c[x].ch; fgc = c[x].fg; bgc = c[x].bg; }
            if (ch & VT_A_WIDE2) continue;
            uint32_t a = ch & VT_A_MASK, cp = VT_CH(ch);
            if ((a & VT_A_BOLD) && fgc < 8) fgc += 8;
            uint32_t fg = t_col(fgc, 1), bg = t_col(bgc, 0);
            if (a & VT_A_DIM) fg = t_mix(fg, bg);
            if (a & VT_A_INVERSE) { uint32_t s = fg; fg = bg; bg = s; }
            if (t_in_sel(t, x, y)) { bg = T_SEL; if (fg == T_SEL) fg = T_FG; }
            int is_cur = show_cur && r == cur_r && x == v->cx;
            if (is_cur) { fg = T_BG; bg = T_CURSOR; }
            int w = (a & VT_A_WIDE) ? 2 : 1, px = T_PAD + x * t->cw;
            if (bg != T_BG) ui_fill(g, px, py, w * t->cw, t->chh, UI_HEX(bg));
            if (cp > ' ' && !(a & VT_A_HIDDEN)) {
                char u[4];
                int k = utf8_encode(cp, u);
                ui_text(g, f, px, py, u, k, UI_HEX(fg));
                if (a & VT_A_BOLD) ui_text(g, f, px + 1, py, u, k, UI_HEX(fg));
            }
            if (a & VT_A_UNDER) ui_fill(g, px, py + asc + 2, w * t->cw, 1, UI_HEX(fg));
            if (a & VT_A_STRIKE) ui_fill(g, px, py + t->chh / 2, w * t->cw, 1, UI_HEX(fg));
        }
    }
    if (t->view) {                       /* where we are in the scrollback */
        char s[48];
        int k = ksnprintf(s, sizeof s, " %d/%d ", t->view, vt_sb_lines(v));
        const struct font *sf = ui_font(UI_FONT_SMALL);
        int tw = ui_text_width(sf, s, k);
        ui_fill(g, pw - tw - 8, 4, tw + 4, ui_font_height(sf), UI_HEX(T_SEL));
        ui_text(g, sf, pw - tw - 6, 4, s, k, UI_HEX(0xFFFFFF));
    }
}

/* ----------------------------------------------------------------- input */
static void t_send(struct term *t, const char *s, int n)
{
    if (t->exited || n <= 0) return;
    t_tty_input(t, s, n);
}
static void t_snap(struct term *t)
{
    if (t->view) { t->view = 0; ui_canvas_invalidate(t->cv, 0, 0, -1, -1); }
}
static void t_paste(struct term *t)
{
    int len = ui_clipboard_get(0, 0);
    if (len <= 0) return;
    char *buf = kmalloc((size_t)len + 1);
    if (!buf) return;
    ui_clipboard_get(buf, (size_t)len + 1);
    for (int i = 0; i < len; i++) if (buf[i] == '\n') buf[i] = '\r';
    int bp = (t->vt->modes & VT_M_BPASTE) != 0;
    if (bp) t_send(t, "\033[200~", 6);
    t_send(t, buf, len);
    if (bp) t_send(t, "\033[201~", 6);
    kmfree(buf);
    t_snap(t);
}
static int t_modparam(uint16_t mods)
{
    return 1 + ((mods & MOD_SHIFT) ? 1 : 0) + ((mods & MOD_ALT) ? 2 : 0) + ((mods & MOD_CTRL) ? 4 : 0);
}
/* xterm's encoding of one key press; 0 if it sends nothing */
static int t_encode(struct term *t, const struct input_key *k, char *out)
{
    uint16_t m = k->mods;
    int ctrl = (m & MOD_CTRL) != 0, alt = (m & MOD_LALT) != 0, shift = (m & MOD_SHIFT) != 0;
    int mp = t_modparam(m & (MOD_SHIFT | MOD_CTRL | MOD_LALT));
    int app = (t->vt->modes & VT_M_APPCURSOR) != 0;
    const char *fin = 0;
    switch (k->code) {
    case KEY_UP: fin = "A"; break;
    case KEY_DOWN: fin = "B"; break;
    case KEY_RIGHT: fin = "C"; break;
    case KEY_LEFT: fin = "D"; break;
    case KEY_HOME: fin = "H"; break;
    case KEY_END: fin = "F"; break;
    case KEY_F1: fin = "P"; break;
    case KEY_F2: fin = "Q"; break;
    case KEY_F3: fin = "R"; break;
    case KEY_F4: fin = "S"; break;
    }
    if (fin) {
        int fkey = k->code >= KEY_F1 && k->code <= KEY_F4;
        if (mp > 1) return ksnprintf(out, 16, "\033[1;%d%s", mp, fin);
        if (app || fkey) return ksnprintf(out, 16, "\033O%s", fin);
        return ksnprintf(out, 16, "\033[%s", fin);
    }
    int tilde = 0;
    switch (k->code) {
    case KEY_INSERT: tilde = 2; break;
    case KEY_DELETE: tilde = 3; break;
    case KEY_PAGEUP: tilde = 5; break;
    case KEY_PAGEDOWN: tilde = 6; break;
    case KEY_F5: tilde = 15; break;
    case KEY_F6: tilde = 17; break;
    case KEY_F7: tilde = 18; break;
    case KEY_F8: tilde = 19; break;
    case KEY_F9: tilde = 20; break;
    case KEY_F10: tilde = 21; break;
    case KEY_F11: tilde = 23; break;
    case KEY_F12: tilde = 24; break;
    }
    if (tilde) return mp > 1 ? ksnprintf(out, 16, "\033[%d;%d~", tilde, mp) : ksnprintf(out, 16, "\033[%d~", tilde);
    int n = 0;
    if (alt) out[n++] = 0x1B;
    switch (k->code) {
    case KEY_ENTER: case KEY_KPENTER: out[n++] = '\r'; return n;
    case KEY_BACKSPACE: out[n++] = ctrl ? 0x08 : 0x7F; return n;
    case KEY_TAB: if (shift) return n + ksnprintf(out + n, 8, "\033[Z"); out[n++] = '\t'; return n;
    case KEY_ESC: out[n++] = 0x1B; return n;
    }
    uint32_t ch = k->ch;
    if (!ch) return 0;
    if (ctrl) {
        if (ch >= 'a' && ch <= 'z') { out[n++] = (char)(ch - 'a' + 1); return n; }
        if (ch >= 'A' && ch <= 'Z') { out[n++] = (char)(ch - 'A' + 1); return n; }
        switch (ch) {
        case ' ': case '2': case '@': out[n++] = 0; return n;
        case '[': case '3': out[n++] = 0x1B; return n;
        case '\\': case '4': out[n++] = 0x1C; return n;
        case ']': case '5': out[n++] = 0x1D; return n;
        case '^': case '6': out[n++] = 0x1E; return n;
        case '_': case '-': case '/': case '7': out[n++] = 0x1F; return n;
        case '8': case '?': out[n++] = 0x7F; return n;
        }
    }
    if (ch == 0x7F || ch == 0x08) { out[n++] = (char)ch; return n; }
    return n + utf8_encode(ch, out + n);
}
static void t_scroll_view(struct term *t, int d)
{
    int max = vt_sb_lines(t->vt);
    if (t->vt->alt) max = 0;
    int nv = KCLAMP(t->view + d, 0, max);
    if (nv != t->view) { t->view = nv; ui_canvas_invalidate(t->cv, 0, 0, -1, -1); }
}
static int t_key(struct term *t, const struct input_key *k)
{
    if (!k->down) return 1;
    uint16_t m = k->mods;
    int ctrl = (m & MOD_CTRL) != 0, shift = (m & MOD_SHIFT) != 0;
    if (shift && !ctrl) {
        if (k->code == KEY_PAGEUP) { t_scroll_view(t, t->rows - 1); return 1; }
        if (k->code == KEY_PAGEDOWN) { t_scroll_view(t, -(t->rows - 1)); return 1; }
        if (k->code == KEY_HOME && !t->vt->alt) { t_scroll_view(t, 1 << 20); return 1; }
        if (k->code == KEY_END && !t->vt->alt) { t_scroll_view(t, -(1 << 20)); return 1; }
    }
    if (ctrl && shift && k->code == KEY_C) { t_copy(t); return 1; }
    if (ctrl && shift && k->code == KEY_V) { t_paste(t); return 1; }
    if (shift && !ctrl && k->code == KEY_INSERT) { t_paste(t); return 1; }
    char out[32];
    int n = t_encode(t, k, out);
    if (n <= 0) return 0;
    if (t->sel) { t->sel = 0; ui_canvas_invalidate(t->cv, 0, 0, -1, -1); }
    t_snap(t);
    t_send(t, out, n);
    return 1;
}
static void t_cell_at(struct term *t, int mx, int my, int *x, int *y)
{
    int cx = (mx - T_PAD) / t->cw, cy = (my - T_PAD) / t->chh;
    if (mx < T_PAD) cx = 0;
    if (my < T_PAD) cy = 0;
    *x = KCLAMP(cx, 0, t->cols - 1);
    *y = KCLAMP(cy, 0, t->rows - 1) - t->view;
}
/* mouse reporting to a program that asked for it (?1000 / ?1006) */
static int t_report(struct term *t, int b, int mx, int my, int release, uint16_t mods)
{
    if (!(t->vt->modes & VT_M_MOUSE) || (mods & MOD_SHIFT)) return 0;
    int x, y;
    t_cell_at(t, mx, my, &x, &y);
    y += t->view;
    char out[32];
    int n;
    if (t->vt->modes & VT_M_MOUSE_SGR) n = ksnprintf(out, sizeof out, "\033[<%d;%d;%d%c", b, x + 1, y + 1, release ? 'm' : 'M');
    else n = ksnprintf(out, sizeof out, "\033[M%c%c%c", (char)(32 + (release ? 3 : b)), (char)(33 + KMIN(x, 222)), (char)(33 + KMIN(y, 222)));
    t_send(t, out, n);
    return 1;
}
static const struct ui_menu_item t_ctx[] = {
    { "Copy", CMD_COPY, MOD_LCTRL | MOD_LSHIFT, KEY_C, 0, 0, 0 },
    { "Paste", CMD_PASTE, MOD_LCTRL | MOD_LSHIFT, KEY_V, 0, 0, 0 },
    { 0, 0, 0, 0, 0, 0, 0 },
    { "Clear scrollback", CMD_CLEAR, 0, 0, 0, 0, 0 },
    { "Reset", CMD_RESET, 0, 0, 0, 0, 0 },
};
static int t_mouse(struct term *t, const struct ui_event *ev)
{
    int mx = ev->mouse.x, my = ev->mouse.y;
    int btn = ev->mouse.button == INPUT_BTN_LEFT ? 0 : ev->mouse.button == INPUT_BTN_MIDDLE ? 1 : 2;
    if (ev->type == UI_EV_MOUSE_DOWN) {
        if (t_report(t, btn, mx, my, 0, ev->mouse.mods)) { t->mouse_down = btn + 1; return 1; }
        if (ev->mouse.button == INPUT_BTN_RIGHT) {
            ui_popup_menu(t->win, mx, my, t_ctx, 5);
            return 1;
        }
        if (ev->mouse.button == INPUT_BTN_MIDDLE) { t_paste(t); return 1; }
        int x, y;
        t_cell_at(t, mx, my, &x, &y);
        t->ax = t->bx = x; t->ay = t->by = y;
        t->sel_mode = ev->mouse.clicks;
        t->sel = ev->mouse.clicks > 1;
        t->selecting = 1;
        ui_canvas_invalidate(t->cv, 0, 0, -1, -1);
        return 1;
    }
    if (ev->type == UI_EV_MOUSE_MOVE) {
        if (!t->selecting) return 1;
        int x, y;
        t_cell_at(t, mx, my, &x, &y);
        if (my < 0) t_scroll_view(t, 1);
        else if (my > T_PAD + t->rows * t->chh) t_scroll_view(t, -1);
        if (x != t->bx || y != t->by) {
            t->bx = x; t->by = y; t->sel = 1;
            ui_canvas_invalidate(t->cv, 0, 0, -1, -1);
        }
        return 1;
    }
    if (ev->type == UI_EV_MOUSE_UP) {
        if (t->mouse_down) { t_report(t, t->mouse_down - 1, mx, my, 1, ev->mouse.mods); t->mouse_down = 0; return 1; }
        if (t->selecting) {
            t->selecting = 0;
            if (t->sel) t_copy(t);
        }
        return 1;
    }
    return 0;
}

/* ---------------------------------------------------------- what to paint again */
/* after output, only the cells that differ from what the window was last told to show are painted
 * again (and the cursor's old and new cell).  Every byte from the program repainted the whole window:  The whole screen is
 * compared (rows x cols cells, some microseconds), not the vt's dirty rows: they miss a few paths and a program often
 * writes a row again as it was.  Scrolled back: the whole view. */
static void t_damage(struct term *t)
{
    struct vt *v = t->vt;
    int R = t->rows, C = t->cols, cur = (v->modes & VT_M_CURSOR) && !t->exited;
    if (t->view || R <= 0 || C <= 0) { t->shd_ok = 0; ui_canvas_invalidate(t->cv, 0, 0, -1, -1); return; }
    if (!t->shd || t->shd_r != R || t->shd_c != C) {
        kmfree(t->shd);
        t->shd = kmalloc(sizeof *t->shd * (size_t)R * (size_t)C);
        t->shd_r = R; t->shd_c = C; t->shd_ok = 0;
    }
    int all = !t->shd || !t->shd_ok, x0 = C, x1 = -1, y0 = R, y1 = -1;
    const struct vt_cell none = { 0, VT_COL_DEFAULT, VT_COL_DEFAULT };
    for (int y = 0; t->shd && y < R; y++) {
        int n = 0;
        const struct vt_cell *c = vt_row(v, y, &n);
        struct vt_cell *s = t->shd + (size_t)y * (size_t)C;
        if (!c || n < 0) n = 0;
        if (n > C) n = C;
        if (!all && n == C && !memcmp(c, s, sizeof *s * (size_t)C)) continue;
        int a = -1, b = -1;
        for (int x = 0; x < C; x++) {
            const struct vt_cell *e = x < n ? &c[x] : &none;
            if (!all && e->ch == s[x].ch && e->fg == s[x].fg && e->bg == s[x].bg) continue;
            s[x] = *e;
            if (a < 0) a = x;
            b = x;
        }
        if (a < 0) continue;
        if (a < x0) x0 = a;
        if (b > x1) x1 = b;
        if (y < y0) y0 = y;
        y1 = y;
    }
    if (all) {
        t->shd_ok = t->shd != 0;
        t->pcx = v->cx; t->pcy = v->cy; t->pcur = cur;
        ui_canvas_invalidate(t->cv, 0, 0, -1, -1);
        return;
    }
    if (cur != t->pcur || v->cx != t->pcx || v->cy != t->pcy) {     /* the cursor's old cell and its new one */
        int cx[2] = { t->pcx, v->cx }, cy[2] = { t->pcy, v->cy }, on[2] = { t->pcur, cur };
        for (int i = 0; i < 2; i++) {
            if (!on[i] || cy[i] < 0 || cy[i] >= R) continue;
            int x = cx[i] < 0 ? 0 : cx[i] >= C ? C - 1 : cx[i];
            if (x < x0) x0 = x;
            if (x > x1) x1 = x;
            if (cy[i] < y0) y0 = cy[i];
            if (cy[i] > y1) y1 = cy[i];
        }
        t->pcx = v->cx; t->pcy = v->cy; t->pcur = cur;
    }
    if (x1 < 0) return;
    x0 = x0 > 0 ? x0 - 1 : 0;                  /* a wide character's other half, a bold glyph's extra pixel */
    x1 = x1 < C - 1 ? x1 + 1 : C - 1;
    int px = x0 ? T_PAD + x0 * t->cw : 0, pw = T_PAD + (x1 + 1) * t->cw - px + (x1 == C - 1 ? T_PAD + t->cw : 0);
    int py = y0 ? T_PAD + y0 * t->chh : 0, ph = T_PAD + (y1 + 1) * t->chh - py + (y1 == R - 1 ? T_PAD + t->chh : 0);
    ui_canvas_invalidate(t->cv, px, py, pw, ph);
}

/* ---------------------------------------------------------- the pty pump */
static void t_close_window(struct term *t) { if (ui_window_alive(t->win)) ui_window_close(t->win); }
static void t_fallback(struct term *t, const char *why);
static void t_pump(struct term *t)
{
    char buf[4096];
    int total = 0, n;
    while (total < 256 * 1024 && (n = t_master_read(t, buf, sizeof buf)) > 0) {
        vt_write(t->vt, buf, n);
        total += n;
    }
    struct vt *v = t->vt;
    if (v->scrolled) {
        int s = v->scrolled;
        v->scrolled = 0;
        if (t->view) t->view = KMIN(t->view + s, vt_sb_lines(v));
        if (t->sel) {
            t->shd_ok = 0;                 /* the selection moved with the text: all of it again */
            t->ay -= s; t->by -= s;
            if (KMIN(t->ay, t->by) < -vt_sb_lines(v)) t->sel = 0;
        }
    }
    if (total) t_damage(t);
    if (v->title_changed) {
        v->title_changed = 0;
        ui_window_set_title(t->win, v->title[0] ? v->title : t_x(t)->mode == TM_RESCUE ? "Rescue Terminal" : "Terminal");
    }
    if (!t->ready && t_reader_idle(t, 0)) { t->ready = 1; klog(KLOG_INFO, "term: ready pid %d", t->pid); }
    if (t->autorun == 1 && t->ar_cmd) {
        uint32_t gen;
        if (t_reader_idle(t, &gen)) {
            t->ar_gen = gen;
            t_send(t, t->ar_cmd, (int)strlen(t->ar_cmd));
            t_send(t, "\r", 1);
            t->autorun = 2;
            klog(KLOG_INFO, "term: autorun typed \"%s\"", t->ar_cmd);
        }
    } else if (t->autorun == 2) {
        uint32_t gen;
        if (t_reader_idle(t, &gen) && gen != t->ar_gen) {
            t->autorun = 3;
            apps_autorun_done = 1;
            klog(KLOG_INFO, "term: autorun done");
        }
    }
    int fg = t_fg_pgrp(t);
    if (fg != t->fg) { t->fg = fg; klog(KLOG_INFO, "term: fg %d%s", fg, fg == t->pid ? " (the shell)" : ""); }
    int st = 0;
    if (!t->exited && t_child_done(t, t->pid, &st)) {
        while ((n = t_master_read(t, buf, sizeof buf)) > 0) vt_write(t->vt, buf, n);
        struct t_shx *x = t_x(t);
        if ((x->mode == TM_SHELL || x->mode == TM_RESCUE) && !x->fell_back && clock_ms() - x->t0 < 3000) {
            int sig = st & 0x7F, code = (st >> 8) & 0xFF;
            if (sig || code == 126 || code == 127) {
                char why[48];
                if (sig) ksnprintf(why, sizeof why, "it was ended by signal %d", sig);
                else ksnprintf(why, sizeof why, "exit status %d", code);
                t_fallback(t, why);
                if (t->pid > 0) return;
            }
        }
        t->exited = 1;
        klog(KLOG_INFO, "term: exit %d", st);
        if (!t->keep_open) { t_close_window(t); return; }
        char m[64];
        int k = ksnprintf(m, sizeof m, "\r\n\033[2m[the command ended: status %d; close the window]\033[m", st);
        vt_write(t->vt, m, k);
        ui_canvas_invalidate(t->cv, 0, 0, -1, -1);
    }
}

/* ------------------------------------------------------------ the shell */
static const char *env_or(const char *name, const char *dflt)
{
#ifdef UI_BACKEND_WAYLAND
    const char *v = dv_getenv(name);
    if (v && *v && strlen(v) < 40 + (name[0] == 'H' ? 60 : 0)) return v;
#else
    (void)name;
#endif
    return dflt;
}
static int t_spawn(struct term *t, const char *shell, char *const argv[], const char *home)
{
    struct t_shx *x = t_x(t);
    char shenv[112], e_home[128], e_user[48], e_log[48];
    ksnprintf(shenv, sizeof shenv, "SHELL=%s", shell);
    /* the account's own (dv-session gives every program its HOME and USER; docs/accounts.md), else as before */
    const char *h = env_or("HOME", "/home/user"), *u = env_or("USER", "user");
    ksnprintf(e_home, sizeof e_home, "HOME=%s", h);
    ksnprintf(e_user, sizeof e_user, "USER=%s", u);
    ksnprintf(e_log, sizeof e_log, "LOGNAME=%s", u);
    char *envp[] = { "TERM=xterm-256color", "COLORTERM=truecolor", e_home, e_user,
                     e_log, shenv, "PATH=/bin:/usr/bin", "LANG=C.UTF-8",
                     "XDG_RUNTIME_DIR=/run/user/1000", "WAYLAND_DISPLAY=wayland-0",
                     "QT_WAYLAND_DISABLE_WINDOWDECORATION=1", 0 };   /* no second title bar from Qt */
    strlcpy(x->shell, shell, sizeof x->shell);
    x->t0 = clock_ms();
    return t_spawn_on_tty(t, shell, argv, envp, home);
}
/* the owner's shell did not start: the built-in shell, with one line saying so */
static void t_fallback(struct term *t, const char *why)
{
    struct t_shx *x = t_x(t);
    const char *b = strrchr(x->shell, '/');
    b = b ? b + 1 : x->shell;
    char m[224];
#ifdef UI_BACKEND_WAYLAND
    int k = ksnprintf(m, sizeof m, "\033[33m%s did not start (%s); this is the built-in shell. "
                      "Type '%s' to try again.\033[m\r\n", b, why, b);
#else
    int k = ksnprintf(m, sizeof m, "\033[33m%s did not start (%s); this is bash.\033[m\r\n", b, why);
#endif
    vt_write(t->vt, m, k);
    ui_canvas_invalidate(t->cv, 0, 0, -1, -1);
    x->fell_back = 1;
#ifdef UI_BACKEND_WAYLAND
    static char *const argv[] = { "-dvsh", 0 };
    t->pid = t_spawn(t, SHELLS_DVSH, argv, env_or("HOME", "/home/user"));
#else
    /* the Rescue Terminal's dvsh is a ring-3 program now: bash is its fallback */
    static char *const argv[] = { "-bash", 0 };
    t->pid = t_spawn(t, "/bin/bash", argv, "/home/user");
#endif
    klog(KLOG_WARN, "term: shell fallback (%s) pid %d", why, t->pid);
}

/* --------------------------------------------------------------- events */
static void t_reply(void *ctx, const char *s, int n) { struct term *t = ctx; t_send(t, s, n); }
static void t_bell(void *ctx)
{
    (void)ctx;
    klog(KLOG_INFO, "term: bell");
    sound_play_event(SOUND_EV_BELL);
}
static void t_fit(struct term *t)
{
    int vw, vh;
    ui_canvas_size(t->cv, &vw, &vh);
    int cols = (vw - 2 * T_PAD) / t->cw, rows = (vh - 2 * T_PAD) / t->chh;
    if (cols < 10) cols = 10;
    if (rows < 3) rows = 3;
    if (cols == t->cols && rows == t->rows) return;
    t->cols = cols; t->rows = rows;
    vt_resize(t->vt, rows, cols);
    t_set_winsize(t, rows, cols);
    t->view = KMIN(t->view, vt_sb_lines(t->vt));
    t->sel = 0;
    klog(KLOG_INFO, "term: resize %dx%d", cols, rows);
    ui_canvas_invalidate(t->cv, 0, 0, -1, -1);
}
static void t_free(struct term *t)
{
#ifdef UI_BACKEND_WAYLAND
    ui_unwatch_fd(t->mfd);
#endif
    t_master_close(t);
    if (!t->exited) t_child_forget(t->pid);
    vt_free(t->vt);
    kmfree(t->shd);
    kmfree(t->ar_cmd);
    for (int i = 0; i < T_MAXREG; i++) if (t_reg[i] == t) t_reg[i] = 0;
    for (int i = 0; i < T_SHX_MAX; i++) if (t_shx_tab[i].t == t) t_shx_tab[i].t = 0;
    kmfree(t);
    term_count--;
}
#ifdef UI_BACKEND_WAYLAND
static void t_state_save(struct term *t, int fd);
static void t_state_restore(struct term *t, int fd);
#endif
static int t_win_event(const struct ui_event *ev)
{
    struct term *t = ui_window_user(ev->win);
    if (!t) return 0;
    switch (ev->type) {
    case UI_EV_TIMER: t_pump(t); return 1;
    case UI_EV_RESIZE: t_fit(t); return 1;
    case UI_EV_DESTROY: t_free(t); return 1;
    case UI_EV_THEME: ui_canvas_invalidate(t->cv, 0, 0, -1, -1); return 1;
#ifdef UI_BACKEND_WAYLAND
    case UI_EV_SAVE_STATE: t_state_save(t, ev->state.fd); return 1;
    case UI_EV_RESTORE_STATE: t_state_restore(t, ev->state.fd); return 1;
#endif
    case UI_EV_COMMAND:
        if (ev->command.id == CMD_COPY) t_copy(t);
        else if (ev->command.id == CMD_PASTE) t_paste(t);
        else if (ev->command.id == CMD_CLEAR) {
            vt_write(t->vt, "\033[3J", 4);
            t->view = 0; t->sel = 0;
            ui_canvas_invalidate(t->cv, 0, 0, -1, -1);
        } else if (ev->command.id == CMD_RESET) {
            vt_reset(t->vt);
            t->view = 0; t->sel = 0;
            ui_canvas_invalidate(t->cv, 0, 0, -1, -1);
        }
        return 1;
    }
    return 0;
}
static int t_cv_event(const struct ui_event *ev)
{
    struct term *t = ui_widget_user(ev->widget);
    if (!t) return 0;
    switch (ev->type) {
    case UI_EV_PAINT: t_paint(t, ev->paint.gc, ev->paint.x, ev->paint.y, ev->paint.w, ev->paint.h); return 1;
    case UI_EV_KEY: return t_key(t, &ev->key);
    case UI_EV_MOUSE_DOWN: case UI_EV_MOUSE_UP: case UI_EV_MOUSE_MOVE: return t_mouse(t, ev);
    case UI_EV_WHEEL:
        if (t->vt->modes & VT_M_MOUSE) {
            t_report(t, ev->wheel.dy > 0 ? 64 : 65, ev->wheel.x, ev->wheel.y, 0, ev->wheel.mods);
        } else if (t->vt->alt) {           /* less, the editor: arrows */
            const char *s = (t->vt->modes & VT_M_APPCURSOR) ? (ev->wheel.dy > 0 ? "\033OA" : "\033OB")
                                                             : (ev->wheel.dy > 0 ? "\033[A" : "\033[B");
            for (int i = 0; i < 3 * KABS_I(ev->wheel.dy); i++) t_send(t, s, 3);
        } else {
            t_scroll_view(t, ev->wheel.dy * 3);
        }
        klog(KLOG_INFO, "term: wheel %d view %d of %d%s", ev->wheel.dy, t->view, vt_sb_lines(t->vt), t->vt->alt ? " (alt screen)" : "");
        return 1;
    }
    return 0;
}

#ifdef UI_BACKEND_WAYLAND
static void t_watch_cb(int fd, int revents, void *arg) { (void)fd; (void)revents; t_pump(arg); }
#endif

static struct term *t_open(int mode, const char *cmd, const char *restored, int rlen)
{
    struct term *t = kzalloc(sizeof *t);
    if (!t) return 0;
    const struct font *f = ui_font(UI_FONT_MONO);
    t->cw = ui_text_width(f, "M", 1);
    t->chh = ui_font_height(f);
    t->cols = 80; t->rows = 24;
    int sw = 0, sh = 0;
    ui_screen_size(&sw, &sh);
    while (t->cols > 40 && t->cols * t->cw + 2 * T_PAD > sw - 80) t->cols--;
    while (t->rows > 8 && t->rows * t->chh + 2 * T_PAD > sh - 170) t->rows--;
    int cw = t->cols * t->cw + 2 * T_PAD, ch = t->rows * t->chh + 2 * T_PAD;
#ifdef UI_BACKEND_WAYLAND
    struct vfs_stat only;                /* a computer with only a terminal (user/shell/dv_shell.c): the whole screen */
    int full = !vfs_stat("/var/lib/devios/terminal-only", &only) && sw > 0 && sh > 0;
    if (full) { cw = sw; ch = sh; t->cols = (sw - 2 * T_PAD) / t->cw; t->rows = (sh - 2 * T_PAD) / t->chh; }
#else
    int full = 0;
#endif
    t->vt = vt_new(t->rows, t->cols, T_SB);
    if (!t->vt || t_pty_open(t)) { if (t->vt) vt_free(t->vt); kmfree(t); return 0; }
    t->vt->reply = t_reply;
    t->vt->bell = t_bell;
    t->vt->ctx = t;
    t->vt->col_fg = T_FG;                /* what OSC 10/11/12 queries are told */
    t->vt->col_bg = T_BG;
    t->vt->col_cursor = T_CURSOR;
    t_set_winsize(t, t->rows, t->cols);
    const char *home = env_or("HOME", "/home/user");
#ifndef UI_BACKEND_WAYLAND
    /* a Terminal from before a core swap: its text, its directory */
    if (mode != TM_CMD && t_sv_next < t_sv_n) {
        struct t_saved *sv = &t_sv[t_sv_next++];
        struct vfs_stat vs;
        restored = sv->text;
        rlen = sv->len;
        if (sv->cwd[0] == '/' && !vfs_stat(sv->cwd, &vs) && S_ISDIR(vs.mode)) home = sv->cwd;
    }
#endif
    if (restored) {
        for (int i = 0; i < rlen; i++) {
            if (restored[i] == '\n') vt_write(t->vt, "\r\n", 2);
            else vt_write(t->vt, restored + i, 1);
        }
        static const char note[] = "\r\n\033[2m-- DeviOS restarted; this is the text from before --\033[m\r\n";
        vt_write(t->vt, note, (int)sizeof note - 1);
    }
    struct ui_window_desc d = {
        .title = mode == TM_RESCUE ? "Rescue Terminal" : "Terminal", .x = UI_POS_CASCADE, .y = UI_POS_CASCADE, .w = cw, .h = ch,
        .min_w = 20 * t->cw + 2 * T_PAD, .min_h = 4 * t->chh + 2 * T_PAD,
        .flags = full ? UI_WIN_FULLSCREEN : UI_WIN_RESIZABLE, .icon = UI_ICON_TERMINAL, .on_event = t_win_event, .user = t };
    t->exited = 1;                       /* until the shell runs: DESTROY must not reap pid 0 */
    term_count++;
    t->win = ui_window_open(&d);
    if (!t->win) { t_master_close(t); vt_free(t->vt); kmfree(t); term_count--; return 0; }
    t->cv = ui_canvas(t->win, 0, 0, cw, ch, UI_CANVAS_FOCUSABLE, t_cv_event, t);
    ui_widget_set_anchor(t->cv, UI_ANCHOR_LEFT | UI_ANCHOR_RIGHT | UI_ANCHOR_TOP | UI_ANCHOR_BOTTOM);
    ui_widget_focus(t->cv);
    ui_window_set_cursor(t->win, UI_CURSOR_IBEAM);
    char path[32];
    t_path(t, path, sizeof path);
    t_x_new(t, mode);
    t->keep_open = mode == TM_CMD;
    if (mode == TM_SHELL) {
        char shell[96], a0[64];
        shells_home_skel();
        shells_pick(shell, sizeof shell);
        const char *b = strrchr(shell, '/');
        ksnprintf(a0, sizeof a0, "-%s", b ? b + 1 : shell);
        char *argv[] = { a0, 0 };
        t->pid = t_spawn(t, shell, argv, home);
        klog(KLOG_INFO, "term: shell %s pid %d", shell, t->pid);
        if (t->pid <= 0) t_fallback(t, kstrerror(t->pid));
    } else if (mode == TM_RESCUE) {
        static char *const argv[] = { "-dvsh", 0 };
        t->pid = t_spawn(t, SHELLS_DVSH, argv, home);
        klog(KLOG_INFO, "term: rescue terminal pid %d", t->pid);
        if (t->pid <= 0) t_fallback(t, kstrerror(t->pid));
    } else {
        char *argv[] = { "dvsh", "-c", (char *)cmd, 0 };
        t->pid = t_spawn(t, SHELLS_DVSH, argv, home);
    }
    for (int i = 0; i < T_MAXREG; i++) if (!t_reg[i]) { t_reg[i] = t; break; }
    if (t->pid <= 0) {
        char m[96];
        int k = ksnprintf(m, sizeof m, "\033[31mcould not start %s (%d)\033[m\r\n", t_x(t)->shell, t->pid);
        vt_write(t->vt, m, k);
        t->keep_open = 1;
    } else t->exited = 0;
#ifdef UI_BACKEND_WAYLAND
    ui_watch_fd(t->mfd, DV_POLLIN, t_watch_cb, t);    /* output wakes the loop; the timer does the rest */
    ui_timer_start(t->win, T_TIMER, 50, 1);
#else
    ui_timer_start(t->win, T_TIMER, 10, 1);
#endif
    klog(KLOG_INFO, "term: open %s %dx%d pid %d", path, t->cols, t->rows, t->pid);
    return t;
}

/* apps.autorun: typed into the first Terminal of the boot.  dv-term is a program per
 * window, so "first" is a mark in /tmp (tmpfs: once per boot) */
static int autorun_pending = 1;
static void t_autorun(struct term *t)
{
    if (!t || !autorun_pending) return;
    autorun_pending = 0;
#ifdef UI_BACKEND_WAYLAND
    const char *cl = kcmdline(), *p = cl ? strstr(cl, "apps.autorun=") : 0;
    if (!p) return;
    int fd = dv_open("/tmp/.dv-term-autorun", 01 | 0100 | 0200 | DV_O_CLOEXEC, 0600);   /* O_WRONLY|O_CREAT|O_EXCL */
    if (fd < 0) return;
    dv_close(fd);
#else
    if (handover_active()) return;   /* no autorun after a core swap */
    const char *cl = kcmdline(), *p = cl ? strstr(cl, "apps.autorun=") : 0;
    if (!p) return;
#endif
    /* apps.autorun takes the REST of the command line (it has spaces) */
    p += 13;
    size_t n = 0;
    while (p[n] && p[n] != '\n' && p[n] != '\r') n++;
    while (n && p[n - 1] == ' ') n--;
    if (!n) return;
    t->ar_cmd = kmalloc(n + 1);
    if (!t->ar_cmd) return;
    memcpy(t->ar_cmd, p, n);
    t->ar_cmd[n] = 0;
    t->autorun = 1;
}

#ifdef UI_BACKEND_WAYLAND
/* ------------------------------------------------------------ dv-term
 * session state: "term 1\ntext N\n" and the screen and
 * scrollback as text; a restarted dv-term shows it above a new shell. */
static void t_state_save(struct term *t, int fd)
{
    if (!t->vt) return;
    int y0 = -vt_sb_lines(t->vt), y1 = t->rows - 1;
    size_t tcap = (size_t)(y1 - y0 + 1) * (size_t)(t->cols * 4 + 1) + 1;
    char *tx = kmalloc(tcap);
    if (!tx) return;
    int n = vt_text(t->vt, 0, y0, t->cols - 1, y1, tx, (int)tcap);
    while (n > 0 && (tx[n - 1] == '\n' || tx[n - 1] == ' ')) n--;
    char h[48];
    int hn = ksnprintf(h, sizeof h, "term 1\ntext %d\n", n);
    dv_write(fd, h, (size_t)hn);
    dv_write(fd, tx, (size_t)n);
    kmfree(tx);
}
static void t_state_restore(struct term *t, int fd)
{
    char *b = kmalloc(1 << 20);
    if (!b) return;
    long n = 0, r;
    while (n < (1 << 20) && (r = dv_read(fd, b + n, (size_t)((1 << 20) - n))) > 0) n += r;
    const char *p = n > 7 && !strncmp(b, "term 1\n", 7) ? strstr(b, "text ") : 0;
    const char *q = p ? strchr(p, '\n') : 0;
    long len = p ? kstrtol(p + 5, 0, 10) : 0;
    if (q && len > 0 && q + 1 + len <= b + n) {
        for (long i = 0; i < len; i++) {
            if (q[1 + i] == '\n') vt_write(t->vt, "\r\n", 2);
            else vt_write(t->vt, q + 1 + i, 1);
        }
        static const char note[] = "\r\n\033[2m-- the Terminal restarted; this is the text from before --\033[m\r\n";
        vt_write(t->vt, note, (int)sizeof note - 1);
        ui_canvas_invalidate(t->cv, 0, 0, -1, -1);
        klog(KLOG_INFO, "term: restored %ld bytes of text", len);
    }
    kmfree(b);
}
#endif

/* ------------------------------------------------------------ the app */
static void term_launch(const char *arg)
{
#ifdef UI_BACKEND_WAYLAND
    t_autorun(t_open(TM_SHELL, 0, 0, 0));
    (void)arg;
#else
    /* the kernel's Terminal is the Rescue Terminal (the "terminal" app's
     * built-in fallback while dv-term is not installed) */
    (void)arg;
    t_autorun(t_open(TM_RESCUE, 0, 0, 0));
#endif
}
#ifndef UI_BACKEND_WAYLAND
void term_rescue_open(void) { t_open(TM_RESCUE, 0, 0, 0); }   /* Ctrl+Alt+Shift+T (wm.c) */
int term_launch_cmd(const char *cmdline)
{
    return t_open(TM_CMD, cmdline, 0, 0) ? 0 : -ENOMEM;
}
#endif

#ifndef UI_BACKEND_WAYLAND
/* Every open Terminal as "T <cwd>\n<bytes>\n<text>\n" (handover.h, TERMS):
 * its scrollback and screen as text, trailing empty lines dropped. */
int term_session_save(char *buf, size_t cap)
{
    size_t o = 0;
    int k;
    for (int i = 0; i < T_MAXREG; i++) {
        struct term *t = t_reg[i];
        if (!t || !t->vt || !ui_window_alive(t->win)) continue;
        char cwd[128] = "/home/user";
        if (t->pid > 0) proc_cwd_of(t->pid, cwd, sizeof cwd);
        int y0 = -vt_sb_lines(t->vt), y1 = t->rows - 1;
        size_t tcap = (size_t)(y1 - y0 + 1) * (size_t)(t->cols * 4 + 1) + 1;
        char *tx = kmalloc(tcap);
        if (!tx) continue;
        int n = vt_text(t->vt, 0, y0, t->cols - 1, y1, tx, (int)tcap);
        while (n > 0 && (tx[n - 1] == '\n' || tx[n - 1] == ' ')) n--;
        char hd[192];
        k = ksnprintf(hd, sizeof hd, "T %s\n%d\n", cwd, n);
        if (o + (size_t)k + (size_t)n + 1 < cap) {
            memcpy(buf + o, hd, (size_t)k);
            memcpy(buf + o + k, tx, (size_t)n);
            buf[o + (size_t)k + (size_t)n] = '\n';
        }
        o += (size_t)k + (size_t)n + 1;
        kmfree(tx);
    }
    if (o < cap) buf[o] = 0;
    return (int)o;
}

void term_session_restore(const char *buf, size_t len)
{
    size_t i = 0;
    t_sv_n = t_sv_next = 0;
    while (i + 2 < len && buf[i] == 'T' && buf[i + 1] == ' ' && t_sv_n < T_MAXREG) {
        struct t_saved *sv = &t_sv[t_sv_n];
        size_t j = i + 2, c = 0;
        while (j < len && buf[j] != '\n') { if (c + 1 < sizeof sv->cwd) sv->cwd[c++] = buf[j]; j++; }
        sv->cwd[c] = 0;
        j++;
        long n = 0;
        while (j < len && buf[j] >= '0' && buf[j] <= '9') n = n * 10 + (buf[j++] - '0');
        j++;
        if (j > len || (size_t)n > len - j) break;
        sv->text = kmalloc((size_t)n + 1);
        if (!sv->text) break;
        memcpy(sv->text, buf + j, (size_t)n);
        sv->len = (int)n;
        t_sv_n++;
        i = j + (size_t)n + 1;
    }
    klog(KLOG_INFO, "term: %d Terminals from before the core swap", t_sv_n);
}

int term_session_open_all(void)
{
    int n = 0;
    while (t_sv_next < t_sv_n) {
        int before = t_sv_next;
        term_launch(0);
        if (t_sv_next == before) break;
        n++;
    }
    return n;
}

/* ------------------------------------------------------------ apps_init */
static const struct ui_app app_terminal = {
    .id = "terminal", .name = "Terminal", .category = "System", .icon = UI_ICON_TERMINAL,
    .launch = term_launch };

static int autostart_looks;
static void apps_autostart(void *arg)
{
    (void)arg;
    char list[96];
    const char *as = kcmdline_get("apps.autostart");
    if (handover_active()) return;      /* after a core swap the session comes back instead */
    if (!as) {
        /* /etc/devios/cmdline (the test laptop's netboot tests) is read when the
         * desktop comes up, after apps_init: look again for 20 s */
        if (++autostart_looks < 40) ktimer_start(500, apps_autostart, 0);
        return;
    }
    strlcpy(list, as, sizeof list);
    for (char *s = list, *e; s && *s; s = e) {
        e = strchr(s, ',');
        if (e) *e++ = 0;
        if (*s) ui_app_launch(s, 0);
    }
}

int apps_open_path(const char *path)
{
    struct vfs_stat st;
    if (vfs_stat(path, &st) == 0 && S_ISDIR(st.mode)) return ui_open_path(path);
    const char *dot = strrchr(path, '.');
    static const char *const text_ext[] = { ".txt", ".c", ".h", ".md", ".sh", ".conf", ".asm", ".py", ".html", ".css",
                                            ".json", ".cfg", ".ini", ".log", 0 };
    if (!dot || strchr(dot, '/')) return ui_app_launch("editor", path);
    for (int i = 0; text_ext[i]; i++) if (!strcasecmp(dot, text_ext[i])) return ui_app_launch("editor", path);
    return ui_open_path(path);
}

/* the Editor (dv-editor) and Settings (dv-settings) are programs of their
 * packages now; the kernel keeps the Terminal's built-in fallback (the Rescue Terminal)
 * and the settings channel (devctl.c) */
void apps_init(void)
{
    ui_app_register(&app_terminal);
    ktimer_start(1500, apps_autostart, 0);
    klog(KLOG_INFO, "apps: the Rescue Terminal registered");
}
#endif /* !UI_BACKEND_WAYLAND */

#ifdef UI_BACKEND_WAYLAND
/* dv-term: the Terminal as its own program, one per window.
 * `dv-term [-e COMMAND]`; started by the session with DV_RESTORE it shows the
 * text the last one had. */
int main(int argc, char **argv)
{
    if (ui_init(argc, argv, "terminal")) return 1;
    const char *cmd = 0;
    for (int i = 1; i + 1 < argc; i++) if (!strcmp(argv[i], "-e")) cmd = argv[i + 1];
    if (cmd) { if (!t_open(TM_CMD, cmd, 0, 0)) return 1; }
    else {
        struct term *t = t_open(TM_SHELL, 0, 0, 0);
        if (!t) return 1;
        if (!ui_restore_pending()) t_autorun(t);
    }
    return ui_run();
}
#endif
