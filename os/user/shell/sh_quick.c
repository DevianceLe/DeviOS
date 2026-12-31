/* sh_quick.c -- dv-shell's volume and brightness (apart): the levels both popups and the tray
 * show, the sliders' look, and the brightness popup (the tray's Brightness button, only with a
 * backlight: a slider and the way to Settings' Display page).  The volume
 * popup is sh_vol.c.  One popup at a time; the sliders are live while you
 * drag.  The kernel owns the levels (protocol 3 in kernel/devshell.h: LEVELS
 * in, VOLUME/BRIGHT/MUTE out); the volume persists in
 * /etc/devios/sound.conf, the brightness here in BRIGHT_CONF (restored once
 * the backlight shows up), so whatever moves it (this popup, Settings'
 * slider, the brightness keys) is kept.
 * Markers: "quick: open volume|brightness", "quick: closed", "quick: volume
 * N", "quick: mute on|off", "quick: brightness N", "ui: quick \"<part>\"
 * x,y,w,h" (screen rectangles, for tests). */
#include "sh.h"
#include "vfs.h"

#define BRIGHT_CONF "/etc/devios/brightness.conf"
#define QW QS_W
#define QH 176
#define QPAD 18
#define ROW 50                  /* the slider row's top (label line) */
#define TRK_X 68                /* the tracks: x from TRK_X to QW - QPAD */
#define TRK_W (QW - QPAD - TRK_X)
#define CTRL_DY 26              /* a row's control line below its label */
#define CTRL_H 36
#define BR_MIN 5                /* Settings' and the keys' floor: never fully dark */

struct sh_levels sh_lv = { -1, 0, 0, -1, 0 };
static uint32_t rd32(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }

static struct ui_layer *L;
static int hot = -1, drag = -1; /* parts: 0 the track, 1 settings */
static int vol_ui, br_ui;       /* what the sliders show (the drag's own value while dragging) */
static uint64_t vol_sent_t, br_sent_t;
static int vol_sent = -1, br_sent = -1;
static int br_saved = -2;       /* -2 not read yet, -1 none */
static int br_restored;
static uint64_t br_save_at;

int qs_is_open(void) { return L ? QS_BRIGHT : vp_is_open() ? QS_VOLUME : 0; }
int qs_has_bright(void) { return sh_lv.known && sh_lv.bright >= 0; }

static struct ui_rect part_rect(int i)
{
    if (!i) return (struct ui_rect){ TRK_X - 8, ROW + CTRL_DY, TRK_W + 16, CTRL_H };
    return (struct ui_rect){ QW - QPAD - 150, QH - 40, 150, 28 };
}

/* ------------------------------------------------------------------ paint */
void qs_speaker(ui_gc *g, int x, int y, ui_color c, int level, int muted)   /* 24x24 box at x, y */
{
    ui_fill_round(g, x + 2, y + 8, 6, 8, 1, c);
    for (int i = 0; i < 7; i++) ui_fill(g, x + 8 + i, y + 7 - i, 1, 10 + 2 * i, c);   /* the cone */
    if (muted) {
        ui_color r = UI_HEX(0xF0506E);
        for (int i = 0; i < 7; i++) { ui_fill(g, x + 16 + i, y + 8 + i, 2, 2, r); ui_fill(g, x + 22 - i, y + 8 + i, 2, 2, r); }
        return;
    }
    int bars = level <= 0 ? 0 : level < 34 ? 1 : level < 67 ? 2 : 3;
    for (int i = 0; i < 3; i++)                     /* stepped bars, the taskbar's power-plan style */
        ui_fill_round(g, x + 17 + i * 3, y + 12 - (2 + i * 3), 2, 4 + i * 6, 1, i < bars ? c : gfx_alpha(c, 70));
}

void qs_sun(ui_gc *g, int x, int y, ui_color c)                              /* 24x24 box: a pixel sun */
{
    gfx_circle(g, (x + 12) * 2, (y + 12) * 2, 10, c);
    static const int8_t d[8][2] = { { 0, -1 }, { 1, -1 }, { 1, 0 }, { 1, 1 }, { 0, 1 }, { -1, 1 }, { -1, 0 }, { -1, -1 } };
    for (int i = 0; i < 8; i++) {
        int r = i & 1 ? 7 : 9;
        ui_fill(g, x + 11 + d[i][0] * r, y + 11 + d[i][1] * r, 3, 3, c);
    }
}

/* a slider's track from x0, w wide, around cy; notches under it when there is room */
void qs_track(ui_gc *g, int x0, int w, int cy, int value, int on, int is_hot, int pressed, int muted, int notches)
{
    ui_color acc = muted ? ui_color_of(UI_C_TEXT_DIM) : ui_cur_theme.accent, dim = ui_color_of(UI_C_TEXT_DISABLED), bord = ui_color_of(UI_C_BORDER);
    ui_fill_round(g, x0, cy - 4, w, 8, 4, ui_color_of(UI_C_SURFACE));
    ui_frame_round(g, x0, cy - 4, w, 8, 4, 1, bord);
    for (int t = 0; notches && t <= 10; t++) {      /* retro notches under the track, a taller one each 50 */
        int tx = x0 + 4 + (w - 8) * t / 10;
        ui_fill(g, tx, cy + 8, 1, t % 5 ? 3 : 6, gfx_alpha(on ? ui_color_of(UI_C_TEXT_DIM) : dim, 150));
    }
    if (!on) value = 0;
    int kx = x0 + 4 + (w - 8) * value / 100;
    if (on && kx > x0 + 2) ui_gradient(g, x0 + 2, cy - 2, kx - x0 - 2, 4, gfx_lerp(acc, 0xFFFFFFFFu, 70), acc);
    int kw = 12, kh = (pressed ? 24 : is_hot ? 22 : 20) - (notches ? 0 : 4);
    ui_fill_round(g, kx - kw / 2 - 1, cy - kh / 2 + 1, kw + 2, kh + 2, 4, UI_ARGB(70, 20, 0, 40));   /* drop */
    ui_fill_round(g, kx - kw / 2, cy - kh / 2, kw, kh, 4, on ? UI_HEX(0xF6F0FF) : gfx_alpha(dim, 160));
    ui_frame_round(g, kx - kw / 2, cy - kh / 2, kw, kh, 4, 1, on ? acc : dim);
    if (on) for (int i = -1; i <= 1; i++) ui_fill(g, kx - 3, cy + i * 4, 6, 1, gfx_alpha(acc, 200));   /* grip lines */
}

/* a popup's ground and title */
void qs_frame(ui_gc *g, int h, const char *title)
{
    ui_color acc = ui_cur_theme.accent;
    ui_fill(g, 0, 0, QW, h, ui_color_of(UI_C_WINDOW));
    ui_gradient(g, 0, 0, QW, 70, gfx_alpha(acc, 46), gfx_alpha(acc, 0));
    for (int y = 4; y < 44; y += 4) ui_fill(g, QW - 64, y, 50, 1, gfx_alpha(acc, 26 + y));   /* scanline stripe, top right */
    ui_frame_round(g, 0, 0, QW, h, UI_START_R, 1, ui_color_of(UI_C_BORDER));
    ui_text(g, ui_font(UI_FONT_BOLD), QPAD, 16, title, -1, ui_color_of(UI_C_TEXT));
}

static void paint(void)
{
    if (vp_is_open()) { vp_repaint(); return; }
    if (!L) return;
    ui_gc g;
    wm_layer_gc(L, &g);
    const struct font *f = ui_font(UI_FONT_BODY), *fs = ui_font(UI_FONT_SMALL);
    ui_color text = ui_color_of(UI_C_TEXT), dim = ui_color_of(UI_C_TEXT_DIM);
    char b[32];
    qs_frame(&g, QH, "Brightness");
    ksnprintf(b, sizeof b, "%d%%", br_ui);
    ui_text(&g, fs, TRK_X, ROW + 4, "This screen", -1, dim);
    ui_text(&g, fs, QW - QPAD - ui_text_width(fs, b, -1), ROW + 4, b, -1, text);
    qs_sun(&g, QPAD + 4, ROW + CTRL_DY + 6, text);
    qs_track(&g, TRK_X, TRK_W, ROW + CTRL_DY + CTRL_H / 2, br_ui, 1, hot == 0, drag == 0, 0, 1);
    ui_fill(&g, 0, QH - 50, QW, 1, ui_color_of(UI_C_BORDER));
    struct ui_rect s = part_rect(1);
    if (hot == 1) ui_fill_round(&g, s.x, s.y, s.w, s.h, 8, gfx_alpha(text, 26));
    const char *st = "Display settings";
    ui_text(&g, f, s.x + s.w - 12 - ui_text_width(f, st, -1), s.y + (s.h - f->line_h) / 2, st, -1, ui_cur_theme.accent);
    wm_layer_damage(L);
}

/* ------------------------------------------------------------------ levels */
static void br_load(void)
{
    void *d = 0;
    size_t n = 0;
    br_saved = -1;
    if (vfs_read_all(BRIGHT_CONF, &d, &n, 256) == 0) {
        const char *s = strstr((const char *)d, "brightness=");
        if (s) br_saved = (int)kstrtol(s + 11, 0, 10);
        kmfree(d);
        if (br_saved > 100) br_saved = 100;
        if (br_saved >= 0 && br_saved < BR_MIN) br_saved = BR_MIN;
    }
}

int qs_volume(void) { return vol_ui; }

void qs_set_volume(int v, int now_too)
{
    v = v < 0 ? 0 : v > 100 ? 100 : v;
    vol_ui = v;
    uint64_t now = wm_now();
    if (v != vol_sent && (now_too || now - vol_sent_t >= 40)) {   /* a drag: at most 25 a second, the last on release */
        sh_simple(SHQ_VOLUME, (uint32_t)v);
        vol_sent = v;
        vol_sent_t = now;
    }
}

static void set_bright(int v, int now_too)
{
    v = v < BR_MIN ? BR_MIN : v > 100 ? 100 : v;
    br_ui = v;
    uint64_t now = wm_now();
    if (v != br_sent && (now_too || now - br_sent_t >= 40)) {
        sh_simple(SHQ_BRIGHT, (uint32_t)v);
        br_sent = v;
        br_sent_t = now;
    }
}

void qs_levels(const uint8_t *p, uint32_t len)
{
    if (len < 16) return;
    struct sh_levels o = sh_lv;
    sh_lv.vol = (int)rd32(p);
    sh_lv.muted = (int)rd32(p + 4);
    sh_lv.ready = (int)rd32(p + 8);
    sh_lv.bright = (int)rd32(p + 12);
    sh_lv.known = 1;
    if (!vp_dragging()) { vol_ui = sh_lv.vol; vol_sent = sh_lv.vol; }      /* a drag's own value wins until release */
    if (drag != 0 && sh_lv.bright >= 0) { br_ui = sh_lv.bright; br_sent = sh_lv.bright; }
    if (sh_lv.bright >= 0) {
        if (br_saved == -2) br_load();
        if (!br_restored) {                         /* the first time the backlight is there: last session's level */
            br_restored = 1;
            if (br_saved >= BR_MIN && br_saved != sh_lv.bright) {
                ui_mk("quick: brightness restored %d%% (was %d%%)", br_saved, sh_lv.bright);
                set_bright(br_saved, 1);
            }
        } else if (sh_lv.bright != br_saved && drag != 0) br_save_at = wm_now() + 1500;
    }
    if (memcmp(&o, &sh_lv, sizeof o)) tb_dirty();
    if (L && !qs_has_bright()) { qs_close(); return; }      /* the driver went: so does the button */
    if (qs_is_open() && memcmp(&o, &sh_lv, sizeof o)) paint();
}

void qs_tick(void)
{
    if (!br_save_at || wm_now() < br_save_at || drag == 0) return;
    br_save_at = 0;
    if (sh_lv.bright < 0 || sh_lv.bright == br_saved) return;
    char b[32];
    int n = ksnprintf(b, sizeof b, "brightness=%d\n", sh_lv.bright);
    if (vfs_write_all(BRIGHT_CONF, b, (size_t)n) == 0) br_saved = sh_lv.bright;
}

/* the tray's wheel and the volume keys' look: +-5 a detent */
void qs_wheel_volume(int detents)
{
    if (!sh_lv.known || !sh_lv.ready || !detents) return;
    int v = vol_ui + 5 * detents;
    if (sh_lv.muted && detents > 0) sh_request(SHQ_MUTE, 0, 0);
    qs_set_volume(v, 1);
    ui_mk("quick: volume %d (wheel)", vol_ui);
    paint();
    tb_dirty();
}

void qs_wheel_bright(int detents)
{
    if (!qs_has_bright() || !detents) return;
    set_bright(br_ui + 5 * detents, 1);
    br_save_at = wm_now() + 1500;
    ui_mk("quick: brightness %d (wheel)", br_ui);
    paint();
    tb_dirty();
}

void qs_mute(void)
{
    if (!sh_lv.known || !sh_lv.ready) return;
    sh_request(SHQ_MUTE, 0, 0);
    ui_mk("quick: mute %s", sh_lv.muted ? "off" : "on");
}

/* ------------------------------------------------------------------ open, close */
static struct ui_layer *open_bright(int btn_cx)
{
    struct sh_area a;                               /* multimon-taskbar: on the monitor of the taskbar pressed */
    sh_pop_area(&a);
    int x = btn_cx - QW / 2, y = a.foot - 8 - QH;
    if (x > a.x + a.w - 8 - QW) x = a.x + a.w - 8 - QW;
    if (x < a.x + 8) x = a.x + 8;
    L = wm_layer_new(LK_START, x, y, QW, QH, 0);
    if (!L) return 0;
    L->radius = UI_START_R;
    L->shadow = GFX_SH_ACTIVE;
    L->visible = 1;
    hot = drag = -1;
    br_ui = sh_lv.bright < 0 ? 0 : sh_lv.bright;
    paint();
    struct ui_rect to = { x, y, QW, QH }, from = { x, y + 16, QW, QH };
    wm_layer_animate(L, AN_FADE_IN, wm_anim_ms(120), from, to, 0, 256, 0);
    ui_mk("quick: open brightness (%d%%)", sh_lv.bright);
    for (int i = 0; i < 2; i++) {
        struct ui_rect r = part_rect(i);
        ui_mk("ui: quick \"%s\" %d,%d,%d,%d", i ? "Display settings" : "Brightness", L->x + r.x, L->y + r.y, r.w, r.h);
    }
    return L;
}

void qs_open(int what, int btn_cx)
{
    if (qs_is_open()) return;
    ui_menu_close_all();
    sm_close();
    if (what == QS_BRIGHT) open_bright(btn_cx);
    else vp_open(btn_cx);
    wm_grab_sync();
    tb_dirty();
}

static void gone(struct ui_layer *l) { wm_layer_free(l); }

void qs_close(void)
{
    if (!qs_is_open()) return;
    if (vp_is_open()) vp_close();
    else {
        struct ui_layer *l = L;
        L = 0;
        drag = hot = -1;
        struct ui_rect from = { l->x, l->y, l->w, l->h }, to = { l->x, l->y + 16, l->w, l->h };
        wm_layer_animate(l, AN_FADE_OUT, wm_anim_ms(100), from, to, 256, 0, gone);
        ui_mk("quick: closed");
    }
    wm_grab_sync();
    tb_dirty();
}

void qs_toggle(int what, int btn_cx)
{
    int same = qs_is_open() == what;
    qs_close();
    if (!same) qs_open(what, btn_cx);
}

/* ------------------------------------------------------------------ input */
static int track_value(int lx)
{
    int v = (lx - TRK_X - 4) * 100 / (TRK_W - 8);
    return v < 0 ? 0 : v > 100 ? 100 : v;
}

/* 1: the popup took the event.  While it is open the shell holds the pointer
 * (wm_grab_sync), so presses anywhere come here first: one outside closes it
 * (and still reaches the taskbar, so its button's own click toggles). */
int qs_mouse(const struct input_event *ev, int x, int y, uint32_t layer)
{
    if (!qs_is_open()) return 0;
    uint8_t down = ev->mouse.changed & ev->mouse.buttons & INPUT_BTN_LEFT;
    uint8_t up = ev->mouse.changed & ~ev->mouse.buttons & INPUT_BTN_LEFT;
    if (vp_dragging() || vp_inside(x, y)) { vp_mouse(ev, x, y); return 1; }
    int lx = L ? x - L->x : -1, ly = L ? y - L->y : -1, inside = lx >= 0 && ly >= 0 && lx < QW && ly < QH;
    if (L && drag >= 0) {
        if (!drag) set_bright(track_value(lx), up != 0);
        if (up) {
            struct ui_rect r = part_rect(1);
            int d = drag;
            drag = -1;
            if (!d) { ui_mk("quick: brightness %d", br_ui); br_save_at = wm_now() + 1500; }
            else if (inside && ui_rect_hit(&r, lx, ly)) {
                qs_close();
                sh_request(SHQ_SETTINGS, "display", 8);      /* a Settings without that page shows Appearance: the slider is there */
                return 1;
            }
        }
        paint();
        return 1;
    }
    if (!inside) {
        if (hot != -1) { hot = -1; paint(); }
        if (down) {
            int on_tb = tb_is_layer(layer);
            if (!(on_tb && tb_on_quick(layer, x))) qs_close();
            return !on_tb;                          /* the taskbar still gets its press */
        }
        return tb_is_layer(layer) ? 0 : 1;
    }
    int h = -1;
    for (int i = 0; i < 2; i++) { struct ui_rect r = part_rect(i); if (ui_rect_hit(&r, lx, ly)) h = i; }
    if (h != hot) { hot = h; paint(); }
    if (ev->mouse.wheel) qs_wheel_bright(ev->mouse.wheel);
    if (down && h >= 0) {
        drag = h;
        if (!h) set_bright(track_value(lx), 1);
        paint();
    }
    return 1;
}

int qs_key(const struct input_key *k)
{
    int kind = qs_is_open();
    if (!kind) return 0;
    if (!k->down) return 1;
    void (*step)(int) = kind == QS_BRIGHT ? qs_wheel_bright : qs_wheel_volume;
    switch (k->code) {
    case KEY_ESC: qs_close(); break;
    case KEY_UP: case KEY_RIGHT: step(1); break;
    case KEY_DOWN: case KEY_LEFT: step(-1); break;
    case KEY_M: if (kind == QS_VOLUME) qs_mute(); break;
    }
    return 1;
}
