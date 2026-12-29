/* gltest.c -- dv-gltest, the "3D test" app (package gl-test): glspin with clicks instead of a
 * command line.
 *
 * It says who draws 3D programs now, the Radeon or the processor, with a switch between the two
 * (gpuinfo gl auto | software, docs/opengl.md); runs glspin's checks and then its bench, and tells
 * the result in plain words.  glspin is a program of its own with its own windows: this one reads its lines.
 *
 * Markers: "gltest: open (<radeon | software | no radeon>)", "gltest: start", "gltest: radeon on|off: <status>",
 * "gltest: done PASS|FAIL|STOPPED checks N failed N drawn <radeon | software | ?> fps N N". */
#include "ui.h"
#include "klib.h"
#include "debug.h"
#include "clock.h"
#include "vfs.h"
#include "dvsys.h"

#define NR_dup2   33
#define NR_fork   57
#define NR_execve 59
#define NR_wait4  61
#define GLSPIN    "/usr/bin/glspin"
#define GPUINFO   "/bin/gpuinfo"

enum { C_START = 1, C_SWITCH, C_SURE, T_TICK = 1 };
enum { D_NONE, D_RADEON, D_SOFTWARE };                    /* who drew the test */
enum { R_ABSENT, R_OFF, R_ON, R_FROZE, R_GIVEN_UP };      /* the Radeon, as gpuinfo gl tells it */
enum { ST_IDLE, ST_CHECKS, ST_BENCH, ST_DONE };
#define W_W 640
#define W_H 640
#define PAD 24

/* what glspin checks, in five questions */
enum { Q_OPEN, Q_COLOUR, Q_PACE, Q_COMPUTE, Q_ERRORS, Q_N };
static const char *const q_text[Q_N] = {
    "3D pictures can be started", "The colours come out right", "It keeps time with the screen",
    "It can calculate, not only draw", "Nothing went wrong on the way" };
static const struct { const char *start; int q; } q_of[] = {
    { "context", Q_OPEN }, { "a 4.x core context", Q_OPEN }, { "pixels read back", Q_COLOUR }, { "vsync on", Q_PACE },
    { "compute shader", Q_COMPUTE } };                    /* everything else: Q_ERRORS */

static struct {
    ui_window *win;
    ui_widget *sw, *btn, *bar;
    int radeon, busy_sw;                                  /* busy_sw: gpuinfo runs */
    char sw_msg[200];
    int st, pid, fd, stopped;
    uint64_t t0;
    char line[700];
    int nline;
    int drawn, npass, nfail, passed, failed_start;        /* passed: glspin's last line said PASS */
    int q_ok[Q_N], q_bad[Q_N];
    int fps[2], nfps;                                     /* 1280x720, 1920x1080 */
    char why[160];
} g;

/* ------------------------------------------------------------ other programs */
/* start av[0] with its output in *rfd: the pid or -errno */
static int start(char *const *av, int *rfd)
{
    int p[2];
    int r = dv_pipe2(p, DV_O_CLOEXEC);
    if (r < 0) return r;
    long pid = dv_syscall(NR_fork, 0, 0, 0, 0, 0, 0);
    if (pid == 0) {
        int nul = dv_open("/dev/null", 0, 0);
        if (nul >= 0) dv_syscall(NR_dup2, nul, 0, 0, 0, 0, 0);
        dv_syscall(NR_dup2, p[1], 1, 0, 0, 0, 0);
        dv_syscall(NR_dup2, p[1], 2, 0, 0, 0, 0);
        dv_syscall(NR_execve, (long)av[0], (long)av, (long)dv_environ, 0, 0, 0);
        dv_exit_group(127);
    }
    dv_close(p[1]);
    if (pid < 0) { dv_close(p[0]); return (int)pid; }
    *rfd = p[0];
    return (int)pid;
}

static int reap(int pid)                                  /* the exit status, 128 + the signal */
{
    int st = 0;
    if (dv_syscall(NR_wait4, pid, (long)&st, 0, 0, 0, 0) < 0) return -1;
    return st & 0x7f ? 128 + (st & 0x7f) : (st >> 8) & 0xff;
}

/* gpuinfo gl [word]: its output; the exit status or -errno */
static int gpuinfo(const char *word, char *out, size_t cap)
{
    char *av[4];
    int fd = -1, k = 0;
    size_t o = 0;
    struct vfs_stat sb;
    out[0] = 0;
    if (vfs_stat(GPUINFO, &sb)) return -ENOENT;           /* the graphics driver has the command: no driver, no Radeon */
    av[k++] = (char *)GPUINFO;
    av[k++] = (char *)"gl";
    if (word) av[k++] = (char *)word;
    av[k] = 0;
    int pid = start(av, &fd);
    if (pid < 0) return pid;
    for (;;) {
        char b[256];
        long n = dv_read(fd, b, sizeof b);
        if (n == -4) continue;
        if (n <= 0) break;
        for (long i = 0; i < n && o + 1 < cap; i++) out[o++] = b[i];
    }
    out[o] = 0;
    dv_close(fd);
    return reap(pid);
}

static int radeon_state(const char *t)
{
    if (strstr(t, "the engine is given up")) return R_GIVEN_UP;
    if (strstr(t, "no Radeon here") || !strstr(t, "OpenGL: driver")) return R_ABSENT;
    if (strstr(t, "did not survive")) return R_FROZE;
    return strstr(t, "/dev/dri is there") ? R_ON : R_OFF;
}

/* ------------------------------------------------------------ the switch */
static void show_switch(void)
{
    ui_widget_set_value(g.sw, g.radeon == R_ON);
    ui_widget_enable(g.sw, g.radeon != R_ABSENT && g.radeon != R_GIVEN_UP && !g.busy_sw && (g.st == ST_IDLE || g.st == ST_DONE));
    ui_window_invalidate(g.win, 0, 0, -1, -1);
}

static char sw_word[12], sw_out[1200];
static int sw_rc;
static void switch_done(void *arg)
{
    (void)arg;
    g.busy_sw = 0;
    int s = radeon_state(sw_out);
    int on = !strcmp(sw_word, "auto");
    g.sw_msg[0] = 0;
    if (sw_rc || (on && s != R_ON)) strlcpy(g.sw_msg, "That did not work: programs still draw with the processor.", sizeof g.sw_msg);
    if (!sw_rc || s == R_ABSENT) g.radeon = s;
    char *nl = strchr(sw_out, '\n');
    if (nl) *nl = 0;
    klog(KLOG_INFO, "gltest: radeon %s: %s", on ? "on" : "off", sw_out);
    if (g.win) show_switch();
}
static void switch_task(void *arg)
{
    (void)arg;
    sw_rc = gpuinfo(sw_word, sw_out, sizeof sw_out);
    ui_post(switch_done, 0);
}
static void switch_to(int on)
{
    if (g.busy_sw) return;
    strlcpy(sw_word, on ? "auto" : "software", sizeof sw_word);
    g.busy_sw = 1;
    g.st = ST_IDLE;                                       /* results of the other one say nothing any more */
    show_switch();
    if (ui_task_spawn(switch_task, 0) < 0) { sw_rc = -1; sw_out[0] = 0; g.busy_sw = 0; show_switch(); }
}

/* ------------------------------------------------------------ the test */
static void finish(void);
static void on_output(int fd, int revents, void *arg);

static int run_part(int bench)
{
    char *av[4];
    int k = 0;
    av[k++] = (char *)GLSPIN;
    if (bench) { av[k++] = (char *)"--bench"; av[k++] = (char *)"5"; }
    av[k] = 0;
    g.nline = 0;
    g.pid = start(av, &g.fd);
    if (g.pid < 0) { g.pid = 0; return -1; }
    g.st = bench ? ST_BENCH : ST_CHECKS;
    ui_watch_fd(g.fd, DV_POLLIN, on_output, 0);
    return 0;
}

static void test_start(void)
{
    struct vfs_stat sb;
    g.stopped = g.passed = g.npass = g.nfail = g.nfps = g.drawn = g.failed_start = 0;
    g.fps[0] = g.fps[1] = 0;
    g.why[0] = 0;
    memset(g.q_ok, 0, sizeof g.q_ok);
    memset(g.q_bad, 0, sizeof g.q_bad);
    g.t0 = clock_ms();
    klog(KLOG_INFO, "gltest: start");
    if (vfs_stat(GLSPIN, &sb) || run_part(0)) {
        strlcpy(g.why, "The test program is not on this computer. Install \"gl-test\" again in Software.", sizeof g.why);
        g.failed_start = 1;
        finish();
        return;
    }
    ui_widget_set_text(g.btn, "Stop");
    ui_widget_show(g.bar, 1);
    ui_progress_set(g.bar, 0);
    ui_timer_start(g.win, T_TICK, 250, 1);
    show_switch();
}

static void test_stop(void)
{
    if (!g.pid) return;
    g.stopped = 1;
    dv_kill(g.pid, 15);                                   /* its end comes through the pipe */
}

static void finish(void)
{
    static const char *const who[3] = { "?", "radeon", "software" };
    g.st = ST_DONE;
    ui_timer_stop(g.win, T_TICK);
    ui_widget_set_text(g.btn, "Start the test");
    ui_widget_show(g.bar, 0);
    klog(KLOG_INFO, "gltest: done %s checks %d failed %d drawn %s fps %d %d%s%s", g.passed ? "PASS" : g.stopped ? "STOPPED" : "FAIL", g.npass + g.nfail, g.nfail,
         who[g.drawn], g.fps[0], g.fps[1], g.why[0] ? ": " : "", g.why);
    show_switch();
}

/* one line of glspin: "glspin:   1.234 <text>", or the last one "glspin: PASS 16 checks" */
static void on_line(const char *l)
{
    if (strncmp(l, "glspin: ", 8)) return;
    l += 8;
    if (!strncmp(l, "PASS", 4)) { g.passed = 1; return; }
    if (!strncmp(l, "FAIL", 4)) return;
    while (*l == ' ' || *l == '.' || (*l >= '0' && *l <= '9')) l++;
    int ok = !strncmp(l, "ok ", 3), bad = !strncmp(l, "FAIL", 4);
    if (ok || bad) {
        l += 4;
        while (*l == ' ') l++;
        int q = Q_ERRORS;
        for (unsigned i = 0; i < KARRAY_SIZE(q_of); i++)
            if (!strncmp(l, q_of[i].start, strlen(q_of[i].start))) q = q_of[i].q;
        if (!strncmp(l, "dlopen", 6)) strlcpy(g.why, "The 3D library (Mesa) is missing or broken.", sizeof g.why);
        if (!strncmp(l, "the window stayed open: closed", 30)) g.stopped = 1;      /* by the user */
        if (ok) { g.npass++; g.q_ok[q]++; }
        else { g.nfail++; g.q_bad[q]++; }
        return;
    }
    if (!strncmp(l, "GL renderer \"", 13)) {
        char r[80];
        size_t k = 0;
        for (l += 13; *l && *l != '"' && k + 1 < sizeof r; l++) r[k++] = *l;
        r[k] = 0;
        g.drawn = strstr(r, "llvmpipe") || strstr(r, "softpipe") || strstr(r, "swrast") ? D_SOFTWARE
                : strstr(r, "AMD") || strstr(r, "Radeon") || strstr(r, "radeonsi") ? D_RADEON : D_NONE;
        return;
    }
    if (g.st == ST_BENCH && !strncmp(l, "bench", 5) && g.nfps < 2) {   /* "bench, vsync off: 1280x720 187.3 fps (...)" */
        const char *f = strstr(l, " fps"), *s = f;
        while (s && s > l && s[-1] != ' ') s--;
        if (f) g.fps[g.nfps++] = (int)kstrtol(s, 0, 10);
    }
}

static void part_over(int rc)
{
    int bench = g.st == ST_BENCH;
    if (bench && !rc && g.nfps < 2) g.stopped = 1;        /* its window was closed */
    if (g.stopped) {                                      /* what failed after that says nothing */
        g.passed = 0;
        memset(g.q_bad, 0, sizeof g.q_bad);
        strlcpy(g.why, "The test was stopped before the end.", sizeof g.why);
        finish();
        return;
    }
    if (rc >= 128) {
        g.passed = 0;
        g.nfail++;
        g.q_bad[Q_ERRORS]++;
        strlcpy(g.why, g.drawn == D_RADEON ? "The test ended early: the Radeon or its driver gave up." : "The test program ended early.", sizeof g.why);
    } else if (rc && !g.nfail && !g.why[0])
        strlcpy(g.why, "The test could not open its window or its 3D picture.", sizeof g.why);
    if (rc >= 128 || (!bench && rc && !g.npass)) { g.passed = 0; finish(); return; }
    if (bench) {
        if (rc || g.nfps < 2) {
            g.passed = 0;
            if (!g.why[0]) strlcpy(g.why, "The speed test did not come to its end.", sizeof g.why);
        }
        finish();
        return;
    }
    if (run_part(1)) {
        g.passed = 0;
        strlcpy(g.why, "The speed test could not start.", sizeof g.why);
        finish();
    } else show_switch();
}

static void on_output(int fd, int revents, void *arg)
{
    char b[512];
    (void)revents; (void)arg;
    long n = dv_read(fd, b, sizeof b);
    if (n == -4 || n == -11) return;
    if (n > 0) {
        for (long i = 0; i < n; i++) {
            if (b[i] == '\n') { g.line[g.nline] = 0; g.nline = 0; on_line(g.line); }
            else if (g.nline + 1 < (int)sizeof g.line) g.line[g.nline++] = b[i];
        }
        ui_window_invalidate(g.win, 0, 0, -1, -1);
        return;
    }
    ui_unwatch_fd(fd);
    dv_close(fd);
    int rc = reap(g.pid);
    g.pid = 0;
    if (!g.win) { ui_quit(); return; }
    part_over(rc);
}

/* ------------------------------------------------------------ the window */
static const char *speed_word(int f)
{
    return f >= 60 ? "smooth" : f >= 30 ? "mostly smooth" : f >= 15 ? "it stutters" : "too slow for a game";
}

static void card(ui_gc *gc, int y, int h)
{
    ui_fill_round(gc, PAD, y, W_W - 2 * PAD, h, 12, ui_color_of(UI_C_SURFACE));
    ui_frame_round(gc, PAD, y, W_W - 2 * PAD, h, 12, 1, ui_color_of(UI_C_BORDER));
}

/* a tick, a cross or a dot in a circle of 20 */
static void mark(ui_gc *gc, int x, int y, int ok, int bad)
{
    ui_color c = bad ? ui_color_of(UI_C_ERROR) : ok ? ui_color_of(UI_C_SUCCESS) : ui_color_of(UI_C_BORDER), w = UI_HEX(0xFFFFFF);
    ui_fill_round(gc, x, y, 20, 20, 10, c);
    for (int d = 0; d < 2; d++) {
        if (bad) { ui_line(gc, x + 6 + d, y + 6, x + 13 + d, y + 13, w); ui_line(gc, x + 13 + d, y + 6, x + 6 + d, y + 13, w); }
        else if (ok) { ui_line(gc, x + 5, y + 10 + d, x + 8, y + 13 + d, w); ui_line(gc, x + 8, y + 13 + d, x + 14, y + 6 + d, w); }
    }
}

static void paint(ui_gc *gc)
{
    const struct font *b = ui_font(UI_FONT_BODY), *bold = ui_font(UI_FONT_BOLD), *head = ui_font(UI_FONT_HEADING);
    ui_color text = ui_color_of(UI_C_TEXT), dim = ui_color_of(UI_C_TEXT_DIM);
    char t[240];
    int x = PAD + 18, r = W_W - PAD - 18;
    ui_fill(gc, 0, 0, W_W, W_H, ui_color_of(UI_C_WINDOW));

    /* who draws */
    card(gc, 20, 142);
    ui_text(gc, b, x, 32, "3D programs are drawn by", -1, dim);
    ui_text(gc, head, x, 52, g.radeon == R_ON ? "the Radeon graphics chip" : "the processor (software)", -1, text);
    const char *s = g.busy_sw ? "Switching\xE2\x80\xA6" : g.sw_msg[0] ? g.sw_msg
        : g.radeon == R_ABSENT ? "DeviOS found no Radeon that it can draw with on this computer."
        : g.radeon == R_FROZE ? "The computer froze when the Radeon drew last time, so the processor draws. Switch it on to try again."
        : g.radeon == R_GIVEN_UP ? "The Radeon stopped answering. It can be tried again after a restart of the computer."
        : g.radeon == R_ON ? "Programs opened from now on use it, but not Firefox and Telegram."
        : "That always works, but it is slower than a graphics chip.";
    ui_text_box(gc, b, (struct ui_rect){ x, 84, r - x, 40 }, s, g.sw_msg[0] && !g.busy_sw ? ui_color_of(UI_C_ERROR) : dim, UI_TEXT_WRAP);

    /* the result */
    int done = g.st == ST_DONE, running = g.st == ST_CHECKS || g.st == ST_BENCH;
    card(gc, 178, 376);
    if (done) {
        const char *v = g.passed ? "PASS" : g.stopped ? "STOPPED" : "FAIL";
        int w = ui_text_width(bold, v, -1) + 28;
        ui_fill_round(gc, x, 194, w, 30, 15, g.passed ? ui_color_of(UI_C_SUCCESS) : g.stopped ? UI_HEX(0x4A6B6B) : ui_color_of(UI_C_ERROR));
        ui_text_box(gc, bold, (struct ui_rect){ x, 194, w, 30 }, v, UI_HEX(0xFFFFFF), UI_ALIGN_CENTER | UI_VALIGN_MIDDLE);
        if (g.why[0]) strlcpy(t, g.why, sizeof t);
        else if (g.passed) ksnprintf(t, sizeof t, "All %d checks came out right.", g.npass);
        else ksnprintf(t, sizeof t, "%d of %d checks went wrong.", g.nfail, g.npass + g.nfail);
        ui_text_box(gc, b, (struct ui_rect){ x + w + 14, 190, r - x - w - 14, 38 }, t, text, UI_VALIGN_MIDDLE | UI_TEXT_WRAP);
    } else
        ui_text_box(gc, b, (struct ui_rect){ x, 190, r - x, 38 },
                    running ? "The test draws in a window of its own, which closes at the end. To stop early, close it."
                            : "A turning 3D scene for about a minute: is the picture right, and how fast is it?", text, UI_VALIGN_MIDDLE | UI_TEXT_WRAP);
    ksnprintf(t, sizeof t, "%s", g.st == ST_IDLE || !g.drawn ? "\xE2\x80\x93" : g.drawn == D_RADEON ? "the Radeon graphics chip" : "the processor (software)");
    ui_text(gc, b, x, 240, "Drawn by", -1, dim);
    ui_text_box(gc, bold, (struct ui_rect){ x + 190, 240, r - x - 190, 22 }, t, text, UI_TEXT_ELLIPSIS);
    int y = 270;
    for (int q = 0; q < Q_N; q++, y += 30) {
        int ok = g.st != ST_IDLE && g.q_ok[q], bad = g.st != ST_IDLE && g.q_bad[q];
        mark(gc, x, y, ok, bad);
        ui_text(gc, b, x + 32, y + (20 - ui_font_height(b)) / 2, q_text[q], -1, ok || bad ? text : dim);
        const char *a = bad ? "no" : ok ? "yes" : g.st == ST_CHECKS ? "\xE2\x80\xA6" : "\xE2\x80\x93";
        ui_text_box(gc, bold, (struct ui_rect){ r - 60, y, 60, 20 }, a, bad ? ui_color_of(UI_C_ERROR) : text, UI_ALIGN_RIGHT | UI_VALIGN_MIDDLE);
    }
    y += 8;
    ui_fill(gc, x, y, r - x, 1, ui_color_of(UI_C_BORDER));
    y += 12;
    static const char *const sz[2] = { "In a window (1280 \xC3\x97 720)", "Large (1920 \xC3\x97 1080)" };
    for (int i = 0; i < 2; i++, y += 50) {
        int have = g.st != ST_IDLE && i < g.nfps;
        ui_text(gc, b, x, y, sz[i], -1, dim);
        if (have) ksnprintf(t, sizeof t, "%d pictures a second", g.fps[i]);
        else strlcpy(t, g.st == ST_BENCH && i == g.nfps ? "measuring\xE2\x80\xA6" : "\xE2\x80\x93", sizeof t);
        ui_text_box(gc, bold, (struct ui_rect){ x + 200, y, r - x - 200, 22 }, t, text, UI_ALIGN_RIGHT);
        if (have) ui_text_box(gc, b, (struct ui_rect){ x + 200, y + 20, r - x - 200, 22 }, speed_word(g.fps[i]), dim, UI_ALIGN_RIGHT);
    }
    if (running)
        ui_text(gc, b, PAD, W_H - 66, g.st == ST_CHECKS ? "Checking the picture\xE2\x80\xA6" : "Measuring the speed\xE2\x80\xA6", -1, dim);
}

static int on_event(const struct ui_event *ev)
{
    switch (ev->type) {
    case UI_EV_PAINT:
        paint(ev->paint.gc);
        return 1;
    case UI_EV_TIMER: {
        int p = (int)((clock_ms() - g.t0) / 45);          /* about 45 s */
        ui_progress_set(g.bar, p > 960 ? 960 : p);
        return 1;
    }
    case UI_EV_COMMAND:
    case UI_EV_CHANGED:
        if (ev->type == UI_EV_COMMAND && ev->command.id == C_START) {
            if (g.pid) test_stop();
            else if (!g.busy_sw) test_start();
            return 1;
        }
        if (ev->type == UI_EV_COMMAND && ev->command.id == C_SURE) {
            if (ev->command.value == 0) switch_to(1);
            else show_switch();
            return 1;
        }
        if (ev->widget && ev->widget == g.sw) {
            int on = ui_widget_value(g.sw);
            if (on == (g.radeon == R_ON) || g.busy_sw) return 1;
            if (!on) { switch_to(0); return 1; }
            static const char *const bt[2] = { "Use the Radeon", "Cancel" };
            ui_message_box(g.win, "Use the Radeon?",
                           "The Radeon's first 3D picture can freeze this computer, so save your work first.\n\n"
                           "If it freezes, hold the power button until it is off. After the next start the processor draws again by itself.",
                           UI_ICON_WARNING, bt, 2, C_SURE);
            return 1;
        }
        return 0;
    case UI_EV_DESTROY:
        g.win = 0;
        if (g.pid) dv_kill(g.pid, 15);
        return 1;
    }
    return 0;
}

int main(int argc, char **argv)
{
    static const char *const nm[5] = { "no radeon", "software", "radeon", "software: it froze", "software: given up" };
    if (ui_init(argc, argv, "gltest")) return 1;
    gpuinfo(0, sw_out, sizeof sw_out);
    g.radeon = radeon_state(sw_out);
    int icon = ui_app_icon_id("gltest");
    struct ui_window_desc d = { "3D test", UI_POS_CENTER, 0, W_W, W_H, W_W, W_H, 0, icon ? icon : UI_ICON_PROGRAM, 0, on_event, 0 };
    g.win = ui_window_open(&d);
    if (!g.win) return 1;
    g.sw = ui_checkbox(g.win, PAD + 18, 126, 420, 28, "Use the Radeon for 3D programs", g.radeon == R_ON, C_SWITCH);
    g.bar = ui_progress(g.win, PAD, W_H - 40, W_W - 3 * PAD - 160, 12);
    ui_widget_show(g.bar, 0);
    g.btn = ui_button(g.win, W_W - PAD - 160, W_H - 60, 160, 40, "Start the test", C_START);
    ui_button_set_style(g.btn, UI_BUTTON_DEFAULT);
    show_switch();
    klog(KLOG_INFO, "gltest: open (%s)", nm[g.radeon]);
    return ui_run();
}
