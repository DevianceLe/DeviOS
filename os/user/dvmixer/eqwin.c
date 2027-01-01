/* eqwin.c -- equalizer: dv-mixer's Equalizer window (package pkg-sound).  The ten bands of dv-sound's
 * equalizer as sliders from -12 to +12 dB with the frequency under each, the preamp, the switch, the presets (the built-in
 * ones and the owner's own: Save, Rename, Delete) and Reset to flat.  Everything goes through /dev/snd/dvctl's SCTLIO_EQ
 * (sndctl.h): it shows what dv-sound has, a change is heard at once (dv-sound glides to it), and a change made elsewhere
 * (`mixer eq`, another window) shows here.  Opened by the mixer's "Equalizer" button (or E), by `dv-mixer --equalizer`
 * (Settings > Sound), and by a second start with --equalizer (dvmixer.c).
 *
 * Mouse: drag a slider (on its knob it does not jump), the wheel over one (0.5 dB a step), a double click: 0 dB.  A slider
 * moved while the equalizer is off turns it on.  A click on a preset loads it (and turns the equalizer on).
 * Keys (no field focused): Left/Right the slider, Up/Down 0.5 dB, PageUp/PageDown 3 dB, Home/End +12 and -12 dB, 0 or Delete
 * 0 dB, Space on and off.
 * Markers: "equalizer: open", "equalizer: band K T" (K 0..9, T tenths of a dB), "equalizer: preamp T", "equalizer: on|off",
 * "equalizer: preset N", "equalizer: reset", "equalizer: save|rename|delete R" (R the answer), "equalizer: state ON PRESET
 * NPRESETS" at each change seen, "ui: eq \"<part>\" x,y,w,h" (content coordinates: each slider by its frequency, "Preamp").
 * A preset's name is never logged (the owner typed it): the list and the name field are private. */
#include "ui.h"
#include "klib.h"
#include "debug.h"
#include "clock.h"
#include "sndctl.h"

void mixer_open_arg(const char *arg);          /* dvmixer.c: a second start's argument */

#define W      880
#define H      440
#define NCOL   (1 + SCTL_EQ_BANDS)             /* column 0: the preamp */
#define CW     54                              /* a column's width */
#define BX     104                             /* the first band's column */
#define TRK0   84                              /* the sliders' top and bottom */
#define TRK1   (H - 84)
#define PX     664                             /* the presets */
#define PW     200
#define MAXP   (20 + SCTL_EQ_OWN)
enum { C_ON = 1, C_LIST, C_NAME, C_SAVE, C_RENAME, C_DELETE, C_RESET, C_REPLACE, C_DELETED, C_SAY, T_TICK = 1 };

static struct {
    ui_window *win;
    ui_widget *on, *list, *name, *save, *rename, *del, *reset;
    int fd, ok, have;                          /* ok: this dv-sound has the equalizer; have: e is its answer */
    uint64_t next_open, sent_t;
    struct sctl_eq e;                          /* the setting, as dv-sound said last */
    int np, nb, shown;                         /* the presets the list has, the built-in ones; the one it shows (-1 none) */
    char names[MAXP][SCTL_EQ_NAME];
    int sel, focus, touched;                   /* the column the keys move (framed once a slider or a key was used) */
    int drag, drag_v, grab, sent_v;            /* drag: the column + 1 (0: none) */
    int quiet;                                 /* the list is being set here: its CHANGED is not the owner's */
    int was_on, was_preset, was_np;            /* for the state marker */
    char pending[SCTL_EQ_NAME];                /* Save: waits for "Replace?" */
} q;

static ui_color al(ui_color c, int a) { return (c & 0x00FFFFFFu) | (ui_color)a << 24; }
static const char *const hz[SCTL_EQ_BANDS] = { "31 Hz", "62 Hz", "125 Hz", "250 Hz", "500 Hz", "1 kHz", "2 kHz", "4 kHz", "8 kHz", "16 kHz" };

/* ------------------------------------------------------------ geometry (content coordinates) */
static int colx(int c) { return c ? BX + (c - 1) * CW : 16; }
static int len(void) { return TRK1 - TRK0 - 20; }
static int y_of(int v) { return TRK0 + 10 + (120 - v) * len() / 240; }
static int v_of(int y)
{
    int v = 120 - (y - TRK0 - 10) * 240 / len();
    v = v >= 0 ? (v + 2) / 5 * 5 : -((-v + 2) / 5 * 5);       /* 0.5 dB steps */
    return v > 120 ? 120 : v < -120 ? -120 : v;
}
static int value(int c)
{
    if (q.drag == c + 1) return q.drag_v;
    return c ? q.e.gain[c - 1] : q.e.preamp;
}
static int col_at(int x, int y)
{
    if (y < TRK0 - 30 || y >= TRK1 + 24) return -1;
    for (int c = 0; c < NCOL; c++) if (x >= colx(c) && x < colx(c) + CW - 4) return c;
    return -1;
}
static void report(void)
{
    for (int c = 0; c < NCOL; c++) klog(KLOG_DEBUG, "ui: eq \"%s\" %d,%d,%d,%d", c ? hz[c - 1] : "Preamp", colx(c), TRK0, CW - 4, TRK1 - TRK0);
}

/* ------------------------------------------------------------ dv-sound */
static void widgets(void);
static void lost(void)
{
    if (q.fd >= 0) dv_close(q.fd);
    q.fd = -1;
    q.ok = q.have = 0;
    q.drag = 0;
    q.next_open = clock_ms() + 1000;
    widgets();
}

/* the presets' names, into the list (only when they changed: the list keeps its place) */
static void names(void)
{
    char nm[MAXP][SCTL_EQ_NAME];
    int n = q.e.npresets < MAXP ? q.e.npresets : MAXP, same = n == q.np && q.e.nbuiltin == q.nb;
    for (int i = 0; i < n; i++) {
        struct sctl_eq p;
        long r = sctl_eq(q.fd, SCTLEQ_PRESET, i, 0, 0, 0, &p);
        if (r == -ENODEV) { lost(); return; }
        strlcpy(nm[i], r < 0 ? "?" : p.name, sizeof nm[i]);
        same &= !strcmp(nm[i], q.names[i]);
    }
    if (same) return;
    memcpy(q.names, nm, sizeof nm);
    q.np = n;
    q.nb = q.e.nbuiltin;
    q.quiet++;
    ui_list_clear(q.list);
    for (int i = 0; i < n; i++) {
        char row[SCTL_EQ_NAME + 8];
        ksnprintf(row, sizeof row, "%s%s", q.names[i], i >= q.nb ? "\tyours" : "");
        ui_list_add(q.list, row, 0);
    }
    q.shown = -2;
    q.quiet--;
}

/* dv-sound's answer is the setting now: the window follows it */
static void took(const struct sctl_eq *e)
{
    q.e = *e;
    q.have = 1;
    if (q.e.npresets != q.np || (q.e.preset >= 0 && (q.e.preset >= q.np || strcmp(q.e.name, q.names[q.e.preset])))) names();
    if (q.fd < 0) return;
    int on = (q.e.flags & SCTLEQF_ON) != 0;
    if (on != q.was_on || q.e.preset != q.was_preset || q.e.npresets != q.was_np) {
        klog(KLOG_INFO, "equalizer: state %s %d %d", on ? "on" : "off", q.e.preset, q.e.npresets);
        q.was_on = on;
        q.was_preset = q.e.preset;
        q.was_np = q.e.npresets;
    }
    widgets();
}

static void load(void)
{
    struct sctl_state st;
    if (sctl_get_state(q.fd, &st) < 0) { lost(); return; }     /* STATE: what changed has been seen */
    if (st.abi < 3) { q.ok = q.have = 0; widgets(); return; }   /* a dv-sound before the equalizer */
    struct sctl_eq e;
    long r = sctl_eq(q.fd, SCTLEQ_GET, 0, 0, 0, 0, &e);
    if (r == -ENODEV) { lost(); return; }
    q.ok = r >= 0;
    if (r >= 0) took(&e);
    else widgets();
}

static long op(int o, int index, int v, const char *name, const char *name2)
{
    if (q.fd < 0 || !q.ok) return -ENODEV;
    struct sctl_eq e;
    memset(&e, 0, sizeof e);
    long r = sctl_eq(q.fd, o, index, v, name, name2, &e);
    if (r == -ENODEV) { lost(); return r; }
    if (r >= 0) took(&e);
    return r;
}

/* column c to v (tenths of a dB).  While a slider is dragged at most 25 a second (tick sends what waits); last: the
 * mouse let go, a key, the wheel.  sent_v: what was sent last in this move (-1000 at its start) */
static void put_col(int c, int v, int last)
{
    uint64_t now = clock_ms();
    v = v > 120 ? 120 : v < -120 ? -120 : v;
    if (q.drag == c + 1) q.drag_v = v;
    if (!q.ok || !q.have || (!last && now - q.sent_t < 40)) return;
    if (last) {                                                 /* the marker first: "equalizer: state" follows it */
        if (c) klog(KLOG_INFO, "equalizer: band %d %d", c - 1, v);
        else klog(KLOG_INFO, "equalizer: preamp %d", v);
    }
    if (v == q.sent_v) return;
    q.sent_v = v;
    q.sent_t = now;
    if (!(q.e.flags & SCTLEQF_ON)) { klog(KLOG_INFO, "equalizer: on"); op(SCTLEQ_ON, 0, 1, 0, 0); }
    op(c ? SCTLEQ_BAND : SCTLEQ_PREAMP, c - 1, v, 0, 0);
}

/* ------------------------------------------------------------ the widgets follow the setting */
static int own(void) { return q.have && q.e.preset >= q.nb && q.e.preset < q.np; }
static void widgets(void)
{
    if (!q.win) return;
    int ok = q.ok && q.have;
    ui_widget_enable(q.on, ok);
    ui_widget_set_value(q.on, ok && (q.e.flags & SCTLEQF_ON));
    ui_widget_enable(q.list, ok);
    ui_widget_enable(q.name, ok);
    ui_widget_enable(q.save, ok);
    ui_widget_enable(q.reset, ok && q.e.preset != 0);                 /* preset 0 is Flat */
    ui_widget_enable(q.rename, ok && own());
    ui_widget_enable(q.del, ok && own());
    int show = ok ? q.e.preset : -1;
    if (show != q.shown) {
        q.quiet++;
        ui_list_select(q.list, show);
        q.quiet--;
        if (show >= q.nb && show < q.np) ui_widget_set_text(q.name, q.names[show]);     /* an own one: its name, to rename it */
        q.shown = show;
    }
    ui_window_invalidate(q.win, 0, 0, -1, -1);
}

/* ------------------------------------------------------------ paint */
static void knob(ui_gc *c, int cx, int y, ui_color k)
{
    ui_fill_round(c, cx - 13, y - 8, 28, 18, 5, UI_ARGB(90, 0, 20, 20));
    ui_fill_round(c, cx - 14, y - 9, 28, 18, 5, ui_tint(UI_T_LIGHT));
    ui_frame_round(c, cx - 14, y - 9, 28, 18, 5, 1, k);
    ui_fill(c, cx - 9, y - 1, 18, 2, k);
}
static void db_text(char *s, size_t cap, int v)
{
    int a = v < 0 ? -v : v;
    if (!v) strlcpy(s, "0", cap);
    else ksnprintf(s, cap, "%c%d.%d", v < 0 ? '-' : '+', a / 10, a % 10);
}

static void paint(ui_gc *c)
{
    const struct font *fs = ui_font(UI_FONT_SMALL), *fb = ui_font(UI_FONT_BOLD);
    ui_color text = ui_color_of(UI_C_TEXT), dim = ui_color_of(UI_C_TEXT_DIM), acc = ui_color_of(UI_C_ACCENT);
    ui_color surf = ui_color_of(UI_C_SURFACE), border = ui_color_of(UI_C_BORDER), win = ui_color_of(UI_C_WINDOW);
    int ok = q.ok && q.have, on = ok && (q.e.flags & SCTLEQF_ON);
    ui_color k = on ? acc : dim;
    ui_fill(c, 0, 0, W, H, win);

    /* what it is doing */
    char s[128];
    if (q.fd < 0) strlcpy(s, "The sound service is not running.", sizeof s);
    else if (!q.ok) strlcpy(s, "The sound service running now has no equalizer: an older one.", sizeof s);
    else if (!q.have) s[0] = 0;
    else if (!on) strlcpy(s, "Off: the sound passes unchanged. A change here turns it on.", sizeof s);
    else ksnprintf(s, sizeof s, "%s: on everything this computer plays%s", q.e.name,      /* a preset's, or "Custom" */
                   (q.e.flags & SCTLEQF_ACTIVE) ? "." : ", flat: unchanged.");
    ui_text_box(c, fs, (struct ui_rect){ 196, 12, PX - 212, 32 }, s, dim, UI_VALIGN_MIDDLE | UI_TEXT_ELLIPSIS);

    /* the cards: the preamp, the bands with the dB scale between */
    int top = TRK0 - 30, bot = TRK1 + 26;
    ui_fill_round(c, colx(0) - 4, top, CW + 4, bot - top, 12, surf);
    ui_frame_round(c, colx(0) - 4, top, CW + 4, bot - top, 12, 1, border);
    ui_fill_round(c, BX - 4, top, SCTL_EQ_BANDS * CW + 4, bot - top, 12, surf);
    ui_frame_round(c, BX - 4, top, SCTL_EQ_BANDS * CW + 4, bot - top, 12, 1, border);
    ui_gradient(c, BX - 3, top + 10, SCTL_EQ_BANDS * CW + 2, 50, al(acc, on ? 34 : 12), al(acc, 0));
    for (int d = 120; d >= -120; d -= 60) {
        int y = y_of(d);
        char t[8];
        ui_fill(c, BX + 4, y, SCTL_EQ_BANDS * CW - 12, 1, al(dim, d ? 50 : 120));
        ksnprintf(t, sizeof t, d > 0 ? "+%d" : "%d", d / 10);
        ui_text_box(c, fs, (struct ui_rect){ colx(0) + CW, y - 8, BX - colx(0) - CW - 8, 16 }, t, dim, UI_ALIGN_RIGHT | UI_VALIGN_MIDDLE);
    }
    ui_text_box(c, fs, (struct ui_rect){ colx(0) + CW, TRK0 - 28, BX - colx(0) - CW - 8, 16 }, "dB", dim, UI_ALIGN_RIGHT | UI_VALIGN_MIDDLE);

    /* the curve the bands make, filled to 0 dB */
    if (ok) {
        int y0 = y_of(0);
        for (int b = 0; b + 1 < SCTL_EQ_BANDS; b++) {
            int xa = colx(b + 1) + (CW - 4) / 2, xb = colx(b + 2) + (CW - 4) / 2, ya = y_of(value(b + 1)), yb = y_of(value(b + 2));
            for (int x = xa; x < xb; x++) {
                int y = ya + (yb - ya) * (x - xa) / (xb - xa);
                if (y != y0) ui_fill(c, x, y < y0 ? y : y0, 1, y < y0 ? y0 - y : y - y0, al(k, on ? 40 : 18));
            }
            ui_line(c, xa, ya, xb, yb, al(k, on ? 220 : 120));
            ui_line(c, xa, ya + 1, xb, yb + 1, al(k, on ? 110 : 60));
        }
    }

    /* each slider */
    for (int col = 0; col < NCOL; col++) {
        int x = colx(col), cx = x + (CW - 4) / 2, v = ok ? value(col) : 0, y = y_of(v), yz = y_of(0);
        char t[16];
        if (q.focus && q.touched && col == q.sel && ok) ui_frame_round(c, x + 1, TRK0 - 26, CW - 6, TRK1 - TRK0 + 48, 8, 2, acc);
        db_text(t, sizeof t, v);
        ui_text_box(c, fb, (struct ui_rect){ x, TRK0 - 24, CW - 4, 18 }, ok ? t : "", on ? text : dim, UI_ALIGN_CENTER | UI_VALIGN_MIDDLE);
        ui_fill_round(c, cx - 3, TRK0 + 4, 6, TRK1 - TRK0 - 8, 3, win);
        ui_frame_round(c, cx - 3, TRK0 + 4, 6, TRK1 - TRK0 - 8, 3, 1, border);
        if (ok && y != yz) ui_fill(c, cx - 1, y < yz ? y : yz, 3, y < yz ? yz - y : y - yz, k);
        if (ok) knob(c, cx, y, k);
        ui_text_box(c, col ? fs : fb, (struct ui_rect){ x - 2, TRK1 + 4, CW, 18 }, col ? hz[col - 1] : "Preamp", text,
                    UI_ALIGN_CENTER | UI_VALIGN_MIDDLE);
    }

    /* the presets */
    ui_text_box(c, fb, (struct ui_rect){ PX, 12, PW, 32 }, "Presets", text, UI_VALIGN_MIDDLE);
    ui_text_box(c, fs, (struct ui_rect){ PX, H - 144, PW, 18 }, "A name for your own preset", dim, UI_VALIGN_MIDDLE | UI_TEXT_ELLIPSIS);
}

/* ------------------------------------------------------------ the presets: Save, Rename, Delete */
static void say(const char *what)
{
    ui_message_box(q.win, "Presets", what, UI_ICON_WARNING, 0, 0, C_SAY);
}
static void why(long r)
{
    if (r == -ENOSPC) { char b[96]; ksnprintf(b, sizeof b, "There are %d presets of your own: delete one first.", SCTL_EQ_OWN); say(b); }
    else if (r == -EEXIST) say("There is another preset with that name.");
    else if (r == -EPERM) say("That is the name of a built-in preset: choose another one.");
    else if (r == -EINVAL) say("That name cannot be a preset's: 1 to 31 letters, not \"Custom\" or a built-in preset's.");
    else if (r == -ENOENT) say("That preset is not there any more.");
    else if (r < 0 && r != -ENODEV) say("The sound service did not take it.");
}
/* the name typed, without spaces at either end; 0: none or too long (said) */
static int typed(char out[SCTL_EQ_NAME], const char *none)
{
    char b[SCTL_EQ_NAME * 2];
    ui_widget_text(q.name, b, sizeof b);
    char *s = b;
    while (*s == ' ') s++;
    size_t n = strlen(s);
    while (n && s[n - 1] == ' ') n--;
    s[n] = 0;
    if (!n) { say(none); return 0; }
    if (n >= SCTL_EQ_NAME) { say("A preset's name has at most 31 letters."); return 0; }
    strlcpy(out, s, SCTL_EQ_NAME);
    return 1;
}
static void save_as(const char *nm)
{
    long r = op(SCTLEQ_SAVE, 0, 0, nm, 0);
    klog(KLOG_INFO, "equalizer: save %ld", r);
    if (r >= 0) names();
    why(r);
    widgets();
}
static void save(void)
{
    char nm[SCTL_EQ_NAME];
    if (!typed(nm, "Type a name for the preset in the box, then Save.")) return;
    for (int i = 0; i < q.np; i++) {
        if (strcasecmp(q.names[i], nm)) continue;
        if (i < q.nb) { why(-EPERM); return; }
        if (i != q.e.preset) {                                  /* another own one of that name: ask */
            static const char *const b[] = { "Replace", "Cancel" };
            strlcpy(q.pending, nm, sizeof q.pending);
            ui_message_box(q.win, "Save the preset", "One of your own presets has this name. Replace what it holds with these sliders?",
                           UI_ICON_QUESTION, b, 2, C_REPLACE);
            return;
        }
    }
    save_as(nm);
}
static void rename_it(void)
{
    char nm[SCTL_EQ_NAME];
    if (!own() || !typed(nm, "Type the new name in the box, then Rename.")) return;
    if (!strcmp(nm, q.names[q.e.preset])) return;
    char old[SCTL_EQ_NAME];
    strlcpy(old, q.names[q.e.preset], sizeof old);
    long r = op(SCTLEQ_RENAME, 0, 0, old, nm);
    klog(KLOG_INFO, "equalizer: rename %ld", r);
    if (r >= 0) names();
    why(r);
    q.shown = -2;
    widgets();
}
static void delete_it(void)
{
    static const char *const b[] = { "Delete", "Cancel" };
    if (!own()) return;
    ui_message_box(q.win, "Delete the preset", "Delete this preset of yours? The sliders stay as they are.", UI_ICON_QUESTION, b, 2, C_DELETED);
}

/* ------------------------------------------------------------ the pointer and the keys */
static void tick(void)
{
    uint64_t now = clock_ms();
    if (q.fd < 0) {
        if (now < q.next_open) return;
        q.next_open = now + 1000;
        if ((q.fd = sctl_open()) >= 0) load();
        else widgets();
        return;
    }
    struct dv_pollfd p = { q.fd, DV_POLLIN, 0 };
    dv_poll(&p, 1, 0);
    if (p.revents & (DV_POLLERR | DV_POLLHUP)) { lost(); return; }
    if (p.revents & DV_POLLIN) load();
    if (q.drag && q.drag_v != q.sent_v) put_col(q.drag - 1, q.drag_v, 0);    /* held still after a quick move */
}

static int key(const struct input_key *k)
{
    if (!k->down || (k->mods & (MOD_CTRL | MOD_ALT)) || !q.ok || !q.have) return 0;
    int c = q.sel, v = value(c), to = v;
    switch (k->code) {
    case KEY_LEFT: if (q.sel) q.sel--; break;
    case KEY_RIGHT: if (q.sel < NCOL - 1) q.sel++; break;
    case KEY_UP: to = v + 5; break;
    case KEY_DOWN: to = v - 5; break;
    case KEY_PAGEUP: to = v + 30; break;
    case KEY_PAGEDOWN: to = v - 30; break;
    case KEY_HOME: to = 120; break;
    case KEY_END: to = -120; break;
    case KEY_0: case KEY_DELETE: to = 0; break;
    case KEY_SPACE: klog(KLOG_INFO, "equalizer: %s", q.e.flags & SCTLEQF_ON ? "off" : "on"); op(SCTLEQ_ON, 0, -1, 0, 0); break;
    default: return 0;
    }
    if (to != v) { q.sent_v = -1000; put_col(c, to, 1); }
    q.focus = q.touched = 1;
    ui_window_invalidate(q.win, 0, 0, -1, -1);
    return 1;
}

static int on_event(const struct ui_event *ev)
{
    int c;
    switch (ev->type) {
    case UI_EV_PAINT: paint(ev->paint.gc); return 1;
    case UI_EV_TIMER: tick(); return 1;
    case UI_EV_FOCUS: q.focus = 1; if (q.fd >= 0) load(); ui_window_invalidate(q.win, 0, 0, -1, -1); return 0;
    case UI_EV_BLUR: q.focus = 0; ui_window_invalidate(q.win, 0, 0, -1, -1); return 0;
    case UI_EV_KEY: return ev->widget ? 0 : key(&ev->key);
    case UI_EV_WHEEL:
        c = col_at(ev->wheel.x, ev->wheel.y);
        if (c < 0 || !q.ok || !q.have) return 0;
        q.sel = c;
        q.sent_v = -1000;
        put_col(c, value(c) + 5 * ev->wheel.dy, 1);
        return 1;
    case UI_EV_MOUSE_DOWN:
        if (ev->widget || !(ev->mouse.button & INPUT_BTN_LEFT) || !q.ok || !q.have) return 0;
        c = col_at(ev->mouse.x, ev->mouse.y);
        if (c < 0) return 0;
        q.sel = c;
        q.focus = q.touched = 1;
        if (ev->mouse.clicks == 2) { q.sent_v = -1000; put_col(c, 0, 1); return 1; }
        q.grab = ev->mouse.y - y_of(value(c));
        if (q.grab < -10 || q.grab >= 10) q.grab = 0;          /* on the knob: it does not jump; beside it: it comes there */
        q.drag_v = value(c);
        q.drag = c + 1;
        q.sent_v = -1000;
        put_col(c, v_of(ev->mouse.y - q.grab), 0);
        ui_window_invalidate(q.win, 0, 0, -1, -1);
        return 1;
    case UI_EV_MOUSE_MOVE:
        if (!q.drag) return 0;
        put_col(q.drag - 1, v_of(ev->mouse.y - q.grab), 0);
        ui_window_invalidate(q.win, 0, 0, -1, -1);
        return 1;
    case UI_EV_MOUSE_UP:
        if (!q.drag) return 0;
        c = q.drag - 1;
        q.drag_v = v_of(ev->mouse.y - q.grab);
        put_col(c, q.drag_v, 1);
        q.drag = 0;
        ui_window_invalidate(q.win, 0, 0, -1, -1);
        return 1;
    case UI_EV_CHANGED:
        if (ev->widget == q.on) { klog(KLOG_INFO, "equalizer: %s", ev->command.value ? "on" : "off"); op(SCTLEQ_ON, 0, ev->command.value ? 1 : 0, 0, 0); return 1; }
        if (ev->widget == q.list && !q.quiet && ev->command.value >= 0) {
            klog(KLOG_INFO, "equalizer: preset %d", ev->command.value);
            op(SCTLEQ_LOAD, ev->command.value, 1, 0, 0);
            return 1;
        }
        return 0;
    case UI_EV_COMMAND:
        switch (ev->command.id) {
        case C_LIST: if (ev->command.value >= 0) { klog(KLOG_INFO, "equalizer: preset %d", ev->command.value); op(SCTLEQ_LOAD, ev->command.value, 1, 0, 0); } return 1;
        case C_NAME: case C_SAVE: save(); return 1;
        case C_RENAME: rename_it(); return 1;
        case C_DELETE: delete_it(); return 1;
        case C_RESET: {
            struct sctl_eq z;
            memset(&z, 0, sizeof z);
            klog(KLOG_INFO, "equalizer: reset");
            if (q.fd >= 0 && q.ok) { long r = sctl_eq(q.fd, SCTLEQ_SET, 0, 0, 0, 0, &z); if (r >= 0) took(&z); else if (r == -ENODEV) lost(); }
            return 1; }
        case C_REPLACE: if (ev->command.value == 0 && q.pending[0]) save_as(q.pending); q.pending[0] = 0; return 1;
        case C_DELETED:
            if (ev->command.value == 0 && own()) {
                char nm[SCTL_EQ_NAME];
                strlcpy(nm, q.names[q.e.preset], sizeof nm);
                long r = op(SCTLEQ_DELETE, 0, 0, nm, 0);
                klog(KLOG_INFO, "equalizer: delete %ld", r);
                if (r >= 0) { names(); ui_widget_set_text(q.name, ""); }
                why(r);
                q.shown = -2;
                widgets();
            }
            return 1;
        case C_SAY: return 1;
        }
        return 0;
    case UI_EV_OPEN: mixer_open_arg(ev->open.arg); return 1;
    case UI_EV_DESTROY:
        if (q.fd >= 0) dv_close(q.fd);
        q.fd = -1;
        q.win = 0;
        q.drag = 0;
        return 1;
    }
    return 0;
}

/* the window, or to the front if it is open */
void eqwin_open(void)
{
    if (q.win && ui_window_alive(q.win)) { ui_window_focus(q.win); return; }
    memset(&q, 0, sizeof q);
    q.fd = -1;
    q.shown = -2;
    q.was_preset = -2;
    q.focus = 1;
    q.sel = 6;                                                  /* 1 kHz */
    int icon = ui_app_icon_id("dvmixer");
    struct ui_window_desc d = { "Equalizer", UI_POS_CENTER, 0, W, H, W, H, 0, icon ? icon : UI_ICON_VOLUME, 0, on_event, 0 };
    q.win = ui_window_open(&d);
    if (!q.win) return;
    q.on = ui_checkbox(q.win, 16, 12, 170, 32, "Equalizer on", 0, C_ON);
    q.list = ui_list(q.win, PX, 48, PW, H - 48 - 150, C_LIST);
    ui_widget_set_private(q.list, 1);                           /* the owner's own names */
    static const int cols[] = { 112, 56 };
    ui_list_set_columns(q.list, cols, 2);
    q.name = ui_textfield(q.win, PX, H - 122, PW - 72, 32, "", C_NAME);
    ui_widget_set_private(q.name, 1);
    q.save = ui_button(q.win, PX + PW - 66, H - 122, 66, 32, "Save", C_SAVE);
    q.rename = ui_button(q.win, PX, H - 46, 98, 34, "Rename", C_RENAME);
    q.del = ui_button(q.win, PX + 102, H - 46, 98, 34, "Delete", C_DELETE);
    q.reset = ui_button(q.win, 16, H - 46, 140, 34, "Reset to flat", C_RESET);
    klog(KLOG_INFO, "equalizer: open");
    report();
    ui_timer_start(q.win, T_TICK, 40, 1);
    tick();
}
