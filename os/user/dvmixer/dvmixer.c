/* dvmixer.c -- dv-mixer, the mixer (package pkg-sound): a strip for each output, input, program
 * and the event sounds, with a fader, mute and a moving level.  Everything goes through dv-sound's
 * /dev/snd/dvctl (user/include/sndctl.h, docs/sound-control.md).
 *
 * Mouse: drag a fader, the wheel over a strip, click Mute; outputs have a balance, inputs a boost where the chip
 * has one; "Use" takes an output or input until something is plugged in or out.
 * app-audio: a program's strip has Output and Input: a menu of the outputs (inputs) it can be heard on (record from)
 * apart from the one in use, as `mixer app NAME output|input` (docs/sound-routes.md).  O and I open them.
 * Keys: Left/Right the strip, Up/Down 5, PageUp/PageDown 20, Home/End 100 and 0, M mute, , and . balance or boost,
 * Enter use, R the programs to 100 %, E the equalizer.
 * equalizer: "Equalizer" (with a dv-sound that has one) opens the Equalizer window (eqwin.c);
 * `dv-mixer --equalizer` (Settings > Sound) opens that one alone; a second start's argument comes to the one running.
 * Markers: "mixer: open N strips", "mixer: strip K set N|mute N|side N|use" (K: the kind), "mixer: route NAME output|input KEY", "ui: mixer
 * \"<part>\" x,y,w,h" (content coordinates; a program by its file's name). */
#include "ui.h"
#include "klib.h"
#include "debug.h"
#include "clock.h"
#include "sndctl.h"

#define MAXI   64
#define SW     104                      /* a strip's width */
#define TOP    14
#define BAR    56                       /* the row of buttons at the bottom */
enum { C_RESET = 1, C_TEST, C_EQ, C_PICK = 100, T_TICK = 1 };     /* C_PICK + j: the menu's choice j (0: the one in use) */
enum { P_NONE, P_FADER, P_MUTE, P_SIDE, P_USE, P_SCROLL, P_ROUT, P_RIN };
#define NOPT 12

static struct {
    ui_window *win;
    ui_widget *reset, *test, *eq;
    int fd, w, h, off, sel, focus;
    uint64_t next_open;
    struct sctl_state st;
    struct sctl_item it[MAXI];
    char who[160];                      /* the programs that record */
    int n, meter[MAXI][2];
    int drag, drag_i, drag_v, sent_v, grab;
    uint64_t sent_t, lv_t;
    int testing;                        /* the microphone test: 1 */
    uint64_t test_end;
    struct sctl_route rt[MAXI];         /* app-audio: each program's route (its id 0: none asked) */
    int has_route;                      /* dv-sound knows routes */
    uint32_t menu_id;                   /* the program whose menu is open */
    int menu_in;                        /* its input's menu (else its output's) */
    char opt[NOPT][16];                 /* the menu's keys, 0 "" */
} g;

static ui_color al(ui_color c, int a) { return (c & 0x00FFFFFFu) | (ui_color)a << 24; }
void eqwin_open(void);                  /* eqwin.c */
void mixer_open_arg(const char *arg);

/* ------------------------------------------------------------ dv-sound */
static void show_buttons(void)
{
    int in = 0;
    for (int i = 0; i < g.n; i++) in |= g.it[i].kind == SCTL_INPUT;
    ui_widget_show(g.test, in);
    ui_widget_set_text(g.test, g.testing ? "Stop the test" : "Test the microphone");
    ui_widget_show(g.eq, g.st.abi >= 3);                                /* a dv-sound with the equalizer */
}

static void report(void)
{
    for (int i = 0; i < g.n; i++) {
        const char *b = g.it[i].kind == SCTL_APP ? strrchr(g.it[i].key, '/') : 0;
        klog(KLOG_DEBUG, "ui: mixer \"%s\" %d,%d,%d,%d", b ? b + 1 : g.it[i].key, 10 + i * SW - g.off, TOP, SW - 8, g.h - BAR - TOP);
    }
}

static void lost(void)
{
    if (g.fd >= 0) dv_close(g.fd);
    g.fd = -1;
    g.n = 0;
    g.testing = 0;
    memset(&g.st, 0, sizeof g.st);
    g.next_open = clock_ms() + 1000;
    show_buttons();
    ui_window_invalidate(g.win, 0, 0, -1, -1);
}

static void load(void)
{
    static struct sctl_item was[MAXI];
    static int m[MAXI][2];
    int wn = g.n;
    uint32_t sel = g.sel < g.n ? g.it[g.sel].id : 0, dr = g.drag && g.drag_i < g.n ? g.it[g.drag_i].id : 0;
    memcpy(was, g.it, sizeof was);
    memcpy(m, g.meter, sizeof m);
    int n = sctl_get_state(g.fd, &g.st) < 0 ? -1 : sctl_get_items(g.fd, g.it, MAXI);
    if (n < 0) { lost(); return; }
    int all = n;
    n = 0;
    g.who[0] = 0;
    for (int i = 0; i < all; i++) {                                    /* one that only records has no volume: the line below names it */
        if (g.it[i].kind == SCTL_APP && (g.it[i].flags & SCTLF_RECORDS)) { if (g.who[0]) strlcat(g.who, ", ", sizeof g.who); strlcat(g.who, g.it[i].name, sizeof g.who); }
        if (!(g.it[i].flags & SCTLF_ONLYREC)) g.it[n++] = g.it[i];
    }
    g.n = n;
    memset(g.meter, 0, sizeof g.meter);
    int moved = n != wn;
    for (int i = 0; i < n; i++) {
        if (i >= wn || was[i].id != g.it[i].id) moved = 1;
        if (g.it[i].id == sel) g.sel = i;
        if (dr && g.it[i].id == dr) { g.drag_i = i; g.it[i].volume = g.drag == P_FADER ? g.drag_v : g.it[i].volume; }
        for (int k = 0; k < wn; k++) if (was[k].id == g.it[i].id) { g.meter[i][0] = m[k][0]; g.meter[i][1] = m[k][1]; }
    }
    if (g.sel >= n) g.sel = n ? n - 1 : 0;
    g.has_route = 0;                                                    /* app-audio: the routes */
    for (int i = 0; i < n; i++) {
        memset(&g.rt[i], 0, sizeof g.rt[i]);
        if (g.it[i].kind != SCTL_APP) continue;
        long r = sctl_route(g.fd, g.it[i].id, 0, 0, 0, 0, &g.rt[i]);
        if (r == -ENOTTY) break;                                        /* a dv-sound before app-audio */
        if (r >= 0) g.has_route = 1;
    }
    int max = n * SW + 12 - g.w;
    if (g.off > max) g.off = max < 0 ? 0 : max;
    show_buttons();
    if (moved) { klog(KLOG_INFO, "mixer: open %d strips", n); report(); }
    ui_window_invalidate(g.win, 0, 0, -1, -1);
}

static void put(int i, int what, int v)
{
    if (g.fd >= 0 && i < g.n && sctl_put(g.fd, g.it[i].id, what, v) == -ENODEV) lost();
}

static void set_volume(int i, int v, int last)
{
    uint64_t now = clock_ms();
    v = v < 0 ? 0 : v > 100 ? 100 : v;
    g.it[i].volume = g.drag_v = v;
    if (v == g.sent_v || (!last && now - g.sent_t < 40)) return;
    g.sent_v = v;
    g.sent_t = now;
    put(i, SCTL_VOLUME, v);
}

static int side_what(const struct sctl_item *t) { return t->flags & SCTLF_BALANCE ? SCTL_BALANCE : t->flags & SCTLF_BOOST ? SCTL_BOOST : 0; }

static void set_side(int i, int v)
{
    struct sctl_item *t = &g.it[i];
    int w = side_what(t);
    if (!w) return;
    v = v > 100 ? 100 : v < (w == SCTL_BALANCE ? -100 : 0) ? (w == SCTL_BALANCE ? -100 : 0) : v;
    if (w == SCTL_BALANCE && v > -8 && v < 8 && g.drag) v = 0;            /* the middle holds */
    if (v == (w == SCTL_BALANCE ? t->balance : t->boost)) return;
    *(w == SCTL_BALANCE ? &t->balance : &t->boost) = v;
    put(i, w, v);
}

/* ------------------------------------------------------------ geometry (content coordinates) */
static int sx(int i) { return 10 + i * SW - g.off; }
static struct ui_rect r_mute(int i) { return (struct ui_rect){ sx(i) + 14, g.h - BAR - 40, SW - 36, 28 }; }
static struct ui_rect r_use(int i) { return (struct ui_rect){ sx(i) + 14, g.h - BAR - 74, SW - 36, 26 }; }
static struct ui_rect r_side(int i) { return (struct ui_rect){ sx(i) + 14, g.h - BAR - 104, SW - 36, 22 }; }
static struct ui_rect r_fader(int i) { return (struct ui_rect){ sx(i) + 14, TOP + 100, 34, g.h - BAR - 116 - (TOP + 100) }; }
static struct ui_rect r_meter(int i) { struct ui_rect f = r_fader(i); return (struct ui_rect){ f.x + 42, f.y, 20, f.h }; }
static int can_use(int i)
{
    int n = 0;
    for (int k = 0; k < g.n; k++) n += g.it[k].kind == g.it[i].kind;
    return (g.it[i].kind == SCTL_OUTPUT || g.it[i].kind == SCTL_INPUT) && n > 1;
}
static struct ui_rect r_bar(void)
{
    int all = g.n * SW + 12, w = g.w - 20;
    if (all <= g.w) return (struct ui_rect){ 0, 0, 0, 0 };
    int t = w * g.w / all;
    return (struct ui_rect){ 10 + (w - t) * g.off / (all - g.w), g.h - BAR - 4, t, 6 };
}
static int hit(struct ui_rect r, int x, int y) { return x >= r.x && y >= r.y && x < r.x + r.w && y < r.y + r.h; }
static int routable(int i) { return g.has_route && g.it[i].kind == SCTL_APP; }

/* app-audio: the name of an output's or input's key ("" the one in use) */
static const char *name_of(int kind, const char *key)
{
    if (!*key) return "In use";
    for (int i = 0; i < g.n; i++) if (g.it[i].kind == kind && sctl_dev_is(&g.it[i], key)) return g.it[i].name;     /* its key, or "#" and its id (abi 2) */
    return key;                                                         /* not there now */
}

/* app-audio: the menu of program i's outputs or inputs, under its button */
static void route_menu(int i, int in)
{
    static struct ui_menu_item m[NOPT + 1];
    const char *cur = in ? g.rt[i].in : g.rt[i].out;
    int kind = in ? SCTL_INPUT : SCTL_OUTPUT, k = 0, n = 0;
    g.menu_id = g.it[i].id;
    g.menu_in = in;
    memset(m, 0, sizeof m);
    strlcpy(g.opt[0], "", sizeof g.opt[0]);
    m[n++] = (struct ui_menu_item){ in ? "The input in use" : "The output in use", C_PICK, 0, 0, !*cur ? UI_MI_CHECKED : 0, 0, 0 };
    m[n++] = (struct ui_menu_item){ 0, 0, 0, 0, 0, 0, 0 };
    for (int j = 0; j < g.n && k + 1 < NOPT; j++) {
        if (g.it[j].kind != kind) continue;
        k++;
        sctl_dev_ref(&g.it[j], g.opt[k]);                              /* sounddevs' keys may be longer than a route holds */
        m[n++] = (struct ui_menu_item){ g.it[j].name, C_PICK + k, 0, 0, sctl_dev_is(&g.it[j], cur) ? UI_MI_CHECKED : 0, 0, 0 };
    }
    struct ui_rect r = in ? r_use(i) : r_side(i);
    ui_popup_menu(g.win, r.x, r.y + r.h, m, n);
}

static void route_pick(int j)
{
    int i = -1;
    for (int k = 0; k < g.n; k++) if (g.it[k].id == g.menu_id) i = k;
    if (i < 0 || j < 0 || j >= NOPT || g.fd < 0) return;
    struct sctl_route *r = &g.rt[i];
    const char *o = g.menu_in ? r->out : g.opt[j], *in = g.menu_in ? g.opt[j] : r->in;
    long rc = sctl_route(g.fd, g.it[i].id, 0, 1, o, in, r);
    const char *b = strrchr(g.it[i].key, '/');
    klog(KLOG_INFO, "mixer: route %s %s %s: %ld", b ? b + 1 : g.it[i].key, g.menu_in ? "input" : "output", g.opt[j][0] ? g.opt[j] : "auto", rc);
    if (rc == -ENODEV) lost();
    ui_window_invalidate(g.win, 0, 0, -1, -1);
}

/* ------------------------------------------------------------ paint */
static void meter(ui_gc *c, int i)
{
    struct ui_rect r = r_meter(i);
    for (int s = 0; s < 2; s++) {
        int x = r.x + s * 11, cells = r.h / 6, lit = g.meter[i][s] * cells / 100;
        for (int k = 0; k < cells; k++) {
            int y = r.y + r.h - 5 - k * 6;
            ui_color on = k * 100 >= cells * 94 ? UI_HEX(0xF0506E) : k * 100 >= cells * 80 ? UI_HEX(0xE8C24A) : ui_color_of(UI_C_ACCENT);
            ui_fill(c, x, y, 9, 4, k < lit ? on : al(ui_color_of(UI_C_TEXT), 22));
        }
    }
}

static void strip(ui_gc *c, int i)
{
    const struct sctl_item *t = &g.it[i];
    const struct font *fs = ui_font(UI_FONT_SMALL), *b = ui_font(UI_FONT_BOLD);
    ui_color text = ui_color_of(UI_C_TEXT), dim = ui_color_of(UI_C_TEXT_DIM), acc = ui_color_of(UI_C_ACCENT), red = UI_HEX(0xF0506E);
    int x = sx(i), h = g.h - BAR - TOP - 6;
    char s[32];
    ui_fill_round(c, x, TOP, SW - 8, h, 12, ui_color_of(UI_C_SURFACE));
    ui_gradient(c, x + 1, TOP + 12, SW - 10, 60, al(acc, (t->flags & (SCTLF_PLAYS | SCTLF_IN_USE | SCTLF_APART)) ? 40 : 14), al(acc, 0));
    ui_frame_round(c, x, TOP, SW - 8, h, 12, i == g.sel && g.focus ? 2 : 1, i == g.sel && g.focus ? acc : ui_color_of(UI_C_BORDER));
    int ic = ui_app_theme_icon(t->icon);
    if (t->kind == SCTL_INPUT) {                                       /* a microphone */
        int mx = x + (SW - 8) / 2;
        ui_fill_round(c, mx - 6, TOP + 12, 12, 18, 6, text);
        ui_frame_round(c, mx - 10, TOP + 18, 20, 18, 9, 2, dim);
        ui_fill_round(c, mx - 6, TOP + 12, 12, 18, 6, text);
        ui_fill(c, mx - 1, TOP + 36, 2, 5, dim);
        ui_fill_round(c, mx - 8, TOP + 41, 16, 2, 1, dim);
    } else ui_icon(c, ic > 0 ? ic : t->kind == SCTL_APP ? UI_ICON_PROGRAM : t->kind == SCTL_EVENTS ? UI_ICON_AUDIO : UI_ICON_VOLUME, 32, x + (SW - 40) / 2, TOP + 12);
    ui_text_box(c, fs, (struct ui_rect){ x + 6, TOP + 48, SW - 20, 34 }, t->name, text, UI_ALIGN_CENTER | UI_VALIGN_MIDDLE | UI_TEXT_WRAP | UI_TEXT_ELLIPSIS);
    if (t->muted) strlcpy(s, "Muted", sizeof s); else ksnprintf(s, sizeof s, "%d%%", t->volume);
    ui_text_box(c, b, (struct ui_rect){ x + 6, TOP + 80, SW - 20, 18 }, s, t->muted ? red : text, UI_ALIGN_CENTER | UI_VALIGN_MIDDLE);
    /* the fader */
    struct ui_rect r = r_fader(i);
    int cx = r.x + r.w / 2, len = r.h - 24, y = r.y + 12 + len - len * t->volume / 100;
    ui_color k = t->muted ? dim : acc;
    for (int q = 0; q <= 10; q++) ui_fill(c, r.x, r.y + 12 + len * q / 10, q % 5 ? 5 : 9, 1, al(dim, 130));
    ui_fill_round(c, cx - 4, r.y + 8, 8, len + 8, 4, ui_color_of(UI_C_WINDOW));
    ui_frame_round(c, cx - 4, r.y + 8, 8, len + 8, 4, 1, ui_color_of(UI_C_BORDER));
    if (y < r.y + 12 + len) ui_fill(c, cx - 2, y, 4, r.y + 12 + len - y, k);
    ui_fill_round(c, cx - 13, y - 8, 28, 18, 5, UI_ARGB(90, 0, 20, 20));
    ui_fill_round(c, cx - 14, y - 9, 28, 18, 5, ui_tint(UI_T_LIGHT));
    ui_frame_round(c, cx - 14, y - 9, 28, 18, 5, 1, k);
    ui_fill(c, cx - 9, y - 1, 18, 2, k);
    meter(c, i);
    /* balance or boost */
    if (side_what(t)) {
        int bal = side_what(t) == SCTL_BALANCE, v = bal ? t->balance : t->boost;
        r = r_side(i);
        ui_fill_round(c, r.x, r.y + 9, r.w, 5, 2, ui_color_of(UI_C_WINDOW));
        if (bal) ui_fill(c, r.x + r.w / 2, r.y + 4, 1, 15, dim);
        ui_text(c, fs, r.x - 9, r.y + 2, bal ? "L" : "", -1, dim);
        ui_text(c, fs, r.x + r.w + 2, r.y + 2, bal ? "R" : "+", -1, dim);
        int p = bal ? (v + 100) * (r.w - 10) / 200 : v * (r.w - 10) / 100;
        ui_fill_round(c, r.x + p, r.y + 4, 10, 15, 4, ui_tint(UI_T_LIGHT));
        ui_frame_round(c, r.x + p, r.y + 4, 10, 15, 4, 1, acc);
    }
    r = r_use(i);
    int use = (t->flags & SCTLF_IN_USE) != 0;
    if (routable(i)) {                                                  /* app-audio: its output and its input */
        const struct sctl_route *q = &g.rt[i];
        for (int w = 0; w < 2; w++) {
            struct ui_rect b = w ? r_use(i) : r_side(i);
            const char *k = w ? q->in : q->out;
            int apart = q->flags & (w ? SCTLR_IN_APART : SCTLR_OUT_APART), main = q->flags & (w ? SCTLR_IN_MAIN : SCTLR_OUT_MAIN);
            ui_fill_round(c, b.x, b.y, b.w, b.h, 7, *k && apart ? al(acc, 110) : ui_color_of(UI_C_RAISED));
            if (*k && !apart && !main) ui_frame_round(c, b.x, b.y, b.w, b.h, 7, 1, UI_HEX(0xE8C24A));   /* chosen, not usable now */
            int dot = w && (t->flags & SCTLF_RECORDS);
            if (dot) ui_fill_round(c, b.x + 5, b.y + b.h / 2 - 3, 6, 6, 3, red);
            char lb[48];
            ksnprintf(lb, sizeof lb, "%s %s", w ? "In:" : "Out:", name_of(w ? SCTL_INPUT : SCTL_OUTPUT, k));
            ui_text_box(c, fs, (struct ui_rect){ b.x + (dot ? 13 : 4), b.y, b.w - (dot ? 16 : 8), b.h }, lb, text,
                        (dot ? 0 : UI_ALIGN_CENTER) | UI_VALIGN_MIDDLE | UI_TEXT_ELLIPSIS);
        }
    } else if (can_use(i)) {
        int apart = !use && (t->flags & SCTLF_APART);
        ui_fill_round(c, r.x, r.y, r.w, r.h, 8, use ? al(acc, 110) : apart ? al(acc, 50) : ui_color_of(UI_C_RAISED));
        ui_text_box(c, fs, r, use ? "In use" : apart ? "Apart" : "Use", text, UI_ALIGN_CENTER | UI_VALIGN_MIDDLE);
    } else if (t->flags & SCTLF_RECORDS) {
        ui_fill_round(c, r.x, r.y + 9, 8, 8, 4, red);
        ui_text_box(c, fs, (struct ui_rect){ r.x + 12, r.y, SW - 34, r.h }, "Records", text, UI_VALIGN_MIDDLE);
    }
    r = r_mute(i);
    ui_fill_round(c, r.x, r.y, r.w, r.h, 8, t->muted ? al(red, 120) : ui_color_of(UI_C_RAISED));
    if (t->muted) ui_frame_round(c, r.x, r.y, r.w, r.h, 8, 1, red);
    ui_text_box(c, fs, r, "Mute", text, UI_ALIGN_CENTER | UI_VALIGN_MIDDLE);
}

static void paint(ui_gc *c, int px, int pw)
{
    ui_fill(c, 0, 0, g.w, g.h, ui_color_of(UI_C_WINDOW));
    for (int i = 0; i < g.n; i++) if (sx(i) < g.w && sx(i) + SW > 0 && sx(i) < px + pw && sx(i) + SW > px) strip(c, i);
    if (!g.n) ui_text_box(c, ui_font(UI_FONT_BODY), (struct ui_rect){ 40, 40, g.w - 80, g.h - BAR - 80 },
                          "The sound service is starting\xE2\x80\xA6", ui_color_of(UI_C_TEXT_DIM), UI_ALIGN_CENTER | UI_VALIGN_MIDDLE | UI_TEXT_WRAP);
    struct ui_rect b = r_bar();
    if (b.w) ui_fill_round(c, b.x, b.y, b.w, b.h, 3, al(ui_color_of(UI_C_TEXT), 90));
    if (g.st.recording) {
        char s[180];
        ksnprintf(s, sizeof s, "Recording now: %s", g.who);
        ui_fill_round(c, 384, g.h - 33, 9, 9, 4, UI_HEX(0xF0506E));
        ui_text_box(c, ui_font(UI_FONT_SMALL), (struct ui_rect){ 400, g.h - 40, g.w - 410 - (g.st.abi >= 3 ? 140 : 0), 22 }, s, ui_color_of(UI_C_TEXT),
                    UI_VALIGN_MIDDLE | UI_TEXT_ELLIPSIS);
    }
}

/* ------------------------------------------------------------ the pointer and the keys */
static void see(int i)                  /* scroll strip i into view */
{
    int a = i * SW, max = g.n * SW + 12 - g.w;
    if (a < g.off) g.off = a;
    if (a + SW + 12 > g.off + g.w) g.off = a + SW + 12 - g.w;
    if (g.off > max) g.off = max;
    if (g.off < 0) g.off = 0;
}

static void mute(int i) { g.it[i].muted = !g.it[i].muted; klog(KLOG_INFO, "mixer: strip %d mute %d", g.it[i].kind, g.it[i].muted); put(i, SCTL_MUTE, g.it[i].muted); }
static void use(int i) { if (can_use(i)) { klog(KLOG_INFO, "mixer: strip %d use", g.it[i].kind); put(i, SCTL_SELECT, 0); } }

static int at(int x, int y, int *what)
{
    *what = P_NONE;
    if (y < TOP || y >= g.h - BAR + 4) return -1;
    if (hit((struct ui_rect){ 0, g.h - BAR - 8, g.w, 14 }, x, y) && r_bar().w) { *what = P_SCROLL; return -1; }
    for (int i = 0; i < g.n; i++) {
        if (x < sx(i) || x >= sx(i) + SW - 8) continue;
        struct ui_rect f = r_fader(i);
        f.w += 8 + r_meter(i).w;                                       /* the meter belongs to the fader */
        *what = hit(f, x, y) ? P_FADER : hit(r_mute(i), x, y) ? P_MUTE : hit(r_use(i), x, y) && routable(i) ? P_RIN :
                hit(r_side(i), x, y) && routable(i) ? P_ROUT : hit(r_use(i), x, y) && can_use(i) ? P_USE :
                hit(r_side(i), x, y) && side_what(&g.it[i]) ? P_SIDE : P_NONE;
        return i;
    }
    return -1;
}

static void drag_to(int x, int y, int last)
{
    int i = g.drag_i;
    if (g.drag == P_FADER) {
        struct ui_rect r = r_fader(i);
        set_volume(i, 100 - (y - g.grab - r.y - 12) * 100 / (r.h - 24), last);
    } else if (g.drag == P_SIDE) {
        struct ui_rect r = r_side(i);
        int v = (x - r.x - 5) * 100 / (r.w - 10);
        set_side(i, g.it[i].flags & SCTLF_BALANCE ? v * 2 - 100 : v);
    } else if (g.drag == P_SCROLL) {
        struct ui_rect b = r_bar();
        int all = g.n * SW + 12, room = g.w - 20 - b.w, o = room > 0 ? (x - g.grab - 10) * (all - g.w) / room : 0;
        g.off = o < 0 ? 0 : o > all - g.w ? all - g.w : o;
    }
}

static int key(const struct input_key *k)
{
    int i = g.sel;
    if (!k->down || !g.n || (k->mods & (MOD_CTRL | MOD_ALT))) return 0;
    struct sctl_item *t = &g.it[i];
    int step = 0, side = side_what(t) == SCTL_BALANCE ? t->balance : t->boost;
    switch (k->code) {
    case KEY_LEFT: if (g.sel) g.sel--; break;
    case KEY_RIGHT: if (g.sel < g.n - 1) g.sel++; break;
    case KEY_UP: step = 5; break;
    case KEY_DOWN: step = -5; break;
    case KEY_PAGEUP: step = 20; break;
    case KEY_PAGEDOWN: step = -20; break;
    case KEY_HOME: step = 100; break;
    case KEY_END: step = -100; break;
    case KEY_M: mute(i); break;
    case KEY_COMMA: set_side(i, side - 10); break;
    case KEY_DOT: set_side(i, side + 10); break;
    case KEY_ENTER: use(i); break;
    case KEY_O: if (routable(i)) route_menu(i, 0); break;
    case KEY_I: if (routable(i)) route_menu(i, 1); break;
    case KEY_R: if (g.fd >= 0) sctl_put(g.fd, 0, SCTL_RESET, 0); klog(KLOG_INFO, "mixer: reset"); break;
    case KEY_E: if (g.st.abi >= 3) eqwin_open(); break;
    default: return 0;
    }
    if (step) { g.sent_v = -1; set_volume(i, t->volume + step, 1); klog(KLOG_INFO, "mixer: strip %d set %d", t->kind, t->volume); }
    g.focus = 1;
    see(g.sel);
    ui_window_invalidate(g.win, 0, 0, -1, -1);
    return 1;
}

static void tick(void)
{
    uint64_t now = clock_ms();
    if (g.fd < 0) {
        if (now < g.next_open) return;
        g.next_open = now + 1000;
        if ((g.fd = sctl_open()) >= 0) load();
        return;
    }
    struct dv_pollfd p = { g.fd, DV_POLLIN, 0 };
    dv_poll(&p, 1, 0);
    if (p.revents & (DV_POLLERR | DV_POLLHUP)) { lost(); return; }
    if (p.revents & DV_POLLIN) load();
    if (g.testing && now >= g.test_end) { g.testing = 0; show_buttons(); }
    if (g.fd < 0 || now - g.lv_t < (g.focus ? 0u : 100u)) return;       /* not in front: 8 a second */
    g.lv_t = now;
    struct sctl_levels lv;
    if (sctl_io(g.fd, SCTLIO_LEVELS, &lv) < 0) { lost(); return; }
    for (int i = 0; i < g.n; i++) {
        int m[2] = { 0, 0 }, ch = 0;
        for (uint32_t k = 0; k < lv.n; k++) if (lv.lv[k].id == g.it[i].id) { m[0] = sctl_meter(lv.lv[k].l); m[1] = sctl_meter(lv.lv[k].r); }
        for (int s = 0; s < 2; s++) {
            int v = m[s] > g.meter[i][s] - 4 ? m[s] : g.meter[i][s] - 4;     /* up at once, down in steps */
            ch |= v != g.meter[i][s];
            g.meter[i][s] = v;
        }
        struct ui_rect r = r_meter(i);
        if (ch && r.x < g.w && r.x + r.w > 0) ui_window_invalidate(g.win, r.x, r.y, r.w, r.h);
    }
}

static int on_event(const struct ui_event *ev)
{
    int what, i;
    switch (ev->type) {
    case UI_EV_PAINT: paint(ev->paint.gc, ev->paint.x, ev->paint.w); return 1;
    case UI_EV_TIMER: tick(); return 1;
    case UI_EV_RESIZE:
        g.w = ev->resize.w;
        g.h = ev->resize.h;
        see(g.sel);
        report();
        ui_window_invalidate(g.win, 0, 0, -1, -1);
        return 0;
    case UI_EV_FOCUS: g.focus = 1; ui_window_invalidate(g.win, 0, 0, -1, -1); return 0;
    case UI_EV_BLUR: g.focus = 0; ui_window_invalidate(g.win, 0, 0, -1, -1); return 0;
    case UI_EV_KEY: return ev->widget ? 0 : key(&ev->key);
    case UI_EV_WHEEL:
        i = at(ev->wheel.x, ev->wheel.y, &what);
        if (i >= 0 && !(ev->wheel.mods & MOD_SHIFT)) {
            g.sent_v = -1;
            if (what == P_SIDE) set_side(i, (side_what(&g.it[i]) == SCTL_BALANCE ? g.it[i].balance : g.it[i].boost) + 10 * ev->wheel.dy);
            else set_volume(i, g.it[i].volume + 5 * ev->wheel.dy, 1);
            klog(KLOG_INFO, "mixer: strip %d set %d", g.it[i].kind, g.it[i].volume);
        } else { int max = g.n * SW + 12 - g.w; g.off -= 60 * ev->wheel.dy; if (g.off > max) g.off = max; if (g.off < 0) g.off = 0; }
        ui_window_invalidate(g.win, 0, 0, -1, -1);
        return 1;
    case UI_EV_MOUSE_DOWN:
        if (ev->widget || !(ev->mouse.button & INPUT_BTN_LEFT)) return 0;
        i = at(ev->mouse.x, ev->mouse.y, &what);
        if (i >= 0) g.sel = i;
        g.drag = what;
        g.drag_i = i;
        g.sent_v = -1;
        g.grab = 0;
        if (what == P_FADER) {
            struct ui_rect r = r_fader(i);
            int y = r.y + 12 + (r.h - 24) * (100 - g.it[i].volume) / 100;
            if (ev->mouse.y >= y - 9 && ev->mouse.y < y + 9 && ev->mouse.x < r.x + r.w) g.grab = ev->mouse.y - y;     /* on the knob: it does not jump */
        } else if (what == P_SCROLL) { struct ui_rect b = r_bar(); g.grab = hit((struct ui_rect){ b.x, 0, b.w, g.h }, ev->mouse.x, ev->mouse.y) ? ev->mouse.x - b.x : b.w / 2; }
        if (what == P_FADER || what == P_SIDE || what == P_SCROLL) drag_to(ev->mouse.x, ev->mouse.y, 1);
        ui_window_invalidate(g.win, 0, 0, -1, -1);
        return 1;
    case UI_EV_MOUSE_MOVE:
        if (g.drag == P_NONE || (g.drag != P_SCROLL && g.drag_i >= g.n)) return 0;
        drag_to(ev->mouse.x, ev->mouse.y, 0);
        ui_window_invalidate(g.win, 0, 0, -1, -1);
        return 1;
    case UI_EV_MOUSE_UP: {
        int d = g.drag, k = g.drag_i;
        if (!d) return 0;
        i = at(ev->mouse.x, ev->mouse.y, &what);
        if (d != P_SCROLL && k < g.n) {
            drag_to(ev->mouse.x, ev->mouse.y, 1);
            if (d == P_FADER) klog(KLOG_INFO, "mixer: strip %d set %d", g.it[k].kind, g.it[k].volume);
            else if (d == P_SIDE) klog(KLOG_INFO, "mixer: strip %d side %d", g.it[k].kind, g.it[k].flags & SCTLF_BALANCE ? g.it[k].balance : g.it[k].boost);
            else if (i == k && what == d && d == P_MUTE) mute(k);
            else if (i == k && what == d && d == P_USE) use(k);
            else if (i == k && what == d && (d == P_ROUT || d == P_RIN)) route_menu(k, d == P_RIN);
        }
        g.drag = P_NONE;
        ui_window_invalidate(g.win, 0, 0, -1, -1);
        return 1; }
    case UI_EV_COMMAND:
        if (ev->command.id >= C_PICK && ev->command.id < C_PICK + NOPT) { route_pick(ev->command.id - C_PICK); return 1; }
        if (ev->command.id == C_RESET) { if (g.fd >= 0) sctl_put(g.fd, 0, SCTL_RESET, 0); klog(KLOG_INFO, "mixer: reset"); return 1; }
        if (ev->command.id == C_EQ) { eqwin_open(); return 1; }
        if (ev->command.id == C_TEST) {
            if (g.fd < 0) return 1;
            int on = !g.testing;
            long r = sctl_io(g.fd, SCTLIO_MICTEST, (void *)(long)on);
            klog(KLOG_INFO, "mixer: microphone test %s: %ld", on ? "start" : "stop", r);
            if (on && r < 0) ui_message_box(g.win, "Test the microphone", r == -EBUSY ? "Another test is running." : "The microphone could not be opened.", UI_ICON_WARNING, 0, 0, 0);
            g.testing = on && r >= 0;
            g.test_end = clock_ms() + 10500;
            show_buttons();
            return 1;
        }
        return 0;
    case UI_EV_OPEN: mixer_open_arg(ev->open.arg); return 1;
    case UI_EV_DESTROY: g.win = 0; g.drag = P_NONE; return 1;
    }
    return 0;
}

static int mixer_open(void)
{
    if (g.win && ui_window_alive(g.win)) { ui_window_focus(g.win); return 0; }
    g.w = 760;
    g.h = 460;
    g.off = 0;
    g.focus = 1;
    int icon = ui_app_icon_id("dvmixer");
    struct ui_window_desc d = { "Mixer", UI_POS_CENTER, 0, g.w, g.h, 530, 400, UI_WIN_RESIZABLE, icon ? icon : UI_ICON_VOLUME, 0, on_event, 0 };
    g.win = ui_window_open(&d);
    if (!g.win) return -1;
    g.reset = ui_button(g.win, 10, g.h - 46, 180, 34, "Programs to 100 %", C_RESET);
    g.test = ui_button(g.win, 200, g.h - 46, 170, 34, "Test the microphone", C_TEST);
    g.eq = ui_button(g.win, g.w - 140, g.h - 46, 130, 34, "Equalizer", C_EQ);
    ui_widget_set_anchor(g.reset, UI_ANCHOR_LEFT | UI_ANCHOR_BOTTOM);
    ui_widget_set_anchor(g.test, UI_ANCHOR_LEFT | UI_ANCHOR_BOTTOM);
    ui_widget_set_anchor(g.eq, UI_ANCHOR_RIGHT | UI_ANCHOR_BOTTOM);
    ui_widget_show(g.test, 0);
    ui_widget_show(g.eq, 0);
    ui_timer_start(g.win, T_TICK, 40, 1);
    if (g.fd >= 0) load();                                              /* opened again: dv-sound is already there */
    tick();
    return 0;
}

/* a second start (the Start menu, the tray, Settings) reaches the one running: --equalizer that window, else the mixer's */
void mixer_open_arg(const char *arg)
{
    if (arg && !strcmp(arg, "--equalizer")) eqwin_open();
    else mixer_open();
}

int main(int argc, char **argv)
{
    if (ui_init(argc, argv, "dvmixer")) return 1;
    g.fd = -1;
    if (argc > 1 && !strcmp(argv[1], "--equalizer")) eqwin_open();
    else if (mixer_open() < 0) return 1;
    return ui_run();
}
