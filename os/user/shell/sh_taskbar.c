/* sh_taskbar.c -- dv-shell's taskbar and Start menu (stage 2):
 * kernel/taskbar.c's, moved to ring 3.  The same three floating pieces (Start
 * and the addon widgets on the left, the open apps in the centre, the tray on
 * the right), the same Start menu (search, pinned grid, apps by category,
 * Restart / Shut down) and the same markers, drawn from the mirrors dv_shell.c
 * keeps of the kernel's apps, windows, widgets and tray.  A click becomes a
 * request (launch, activate a window, the widget's app, Settings, mute, the
 * update toast, power); the sensors and the power plan are read from /proc
 * here, as the kernel did. */
#include "sh.h"
#include "vfs.h"

struct ui_layer *tb_layer, *sm_layer;

#define TB_BTN_W   48
#define TB_WIN_W   200
#define TB_PAD     4
#define BTN_MAX    40
#define TB_PY 3
#define TB_PH (UI_TB_H - 10)
#define TB_BY (TB_PY + 2)
#define TB_BH (TB_PH - 4)

struct tbtn {
    int kind;                    /* 1 start, 3 window, 4 network, 5 volume, 6 clock, 7 updates,
                                    8 sensors, 9 power plan, 10 widget, 11 brightness, 12 microphone */
    int x, w;
    int app;                     /* widget index (kind 10) */
    int win;                     /* index in sh_wins (kind 3), -1 none */
    int active;
};
static struct tbtn btns[BTN_MAX];
static int nbtn, hot = -1, pressed = -1;
static int dirty = 1;
static struct ui_rect tb_piece[3];
static struct ui_layer *date_tip, *sens_tip_l, *mic_tip_l;
static char clock_was[16];

static const uint32_t TB_TEXT = 0xFFE6FAF9u;
static ui_color lilac(int a) { return UI_ARGB(a, 0xE6, 0xFA, 0xF9); }

void tb_dirty(void) { dirty = 1; }

/* ------------------------------------------------------------------ sensors and power plan */
#define SENS_CONF "/etc/devios/sensors.conf"
static char sens_txt[48], sens_detail[384], sens_fan[12], sens_man[8], sens_modes[64], sens_lvls[32];
static int sens_kbd = -1, sens_kbd_max;
static uint64_t sens_next;
static struct ui_menu_item sens_items[16];
static void sens_tip(int on, int bx);

static int sensors_shown(void)           /* Settings > Appearance writes it in the kernel; read it each time */
{
    void *d = 0;
    size_t n = 0;
    int on = 1;
    if (vfs_read_all(SENS_CONF, &d, &n, 256) == 0) {
        const char *s = strstr((const char *)d, "show=");
        if (s) on = s[5] != '0';
        kmfree(d);
    }
    return on;
}

static void sens_poll(uint64_t now)
{
    if (now < sens_next) return;
    sens_next = now + 2000;
    char t[sizeof sens_txt] = "", dt[sizeof sens_detail] = "";
    void *d = 0;
    size_t n = 0;
    if (sensors_shown() && vfs_read_all("/proc/sensors", &d, &n, 2048) == 0) {
        const char *s = d, *e = strchr(s, '\n');
        size_t k = e ? (size_t)(e - s) : strlen(s);
        if (k >= sizeof t) k = sizeof t - 1;
        memcpy(t, s, k);
        t[k] = 0;
        sens_fan[0] = sens_man[0] = sens_modes[0] = sens_lvls[0] = 0;
        sens_kbd = -1;
        size_t o = 0;
        for (const char *l = e ? e + 1 : ""; *l; ) {
            const char *le = strchr(l, '\n');
            size_t ll = le ? (size_t)(le - l) + 1 : strlen(l);
            if (*l == '@') {
                if (!strncmp(l, "@fan ", 5)) {         /* "@fan MODE NOW HOT MANUAL-LEVEL" */
                    size_t j = 0;
                    const char *q = l + 5;
                    for (; *q && *q != ' ' && *q != '\n' && j < sizeof sens_fan - 1; q++) sens_fan[j++] = *q;
                    sens_fan[j] = 0;
                    int w = 0;
                    for (q = l + 5; *q && *q != '\n' && w < 3; q++) if (*q == ' ') w++;
                    j = 0;
                    if (w == 3) for (; *q && *q != ' ' && *q != '\n' && j < sizeof sens_man - 1; q++) sens_man[j++] = *q;
                    sens_man[j] = 0;
                } else if (!strncmp(l, "@fanmodes ", 10) || !strncmp(l, "@fanlevels ", 11)) {
                    char *o = l[4] == 'm' ? sens_modes : sens_lvls;
                    size_t cap = l[4] == 'm' ? sizeof sens_modes : sizeof sens_lvls, j = 0;
                    for (const char *q = strchr(l, ' ') + 1; *q && *q != '\n' && j < cap - 1; q++) o[j++] = *q;
                    o[j] = 0;
                } else if (!strncmp(l, "@kbd ", 5)) {
                    sens_kbd = (int)kstrtol(l + 5, 0, 10);
                    const char *q = strchr(l + 5, ' ');
                    sens_kbd_max = q ? (int)kstrtol(q + 1, 0, 10) : 1;
                }
            } else if (o + ll < sizeof dt) { memcpy(dt + o, l, ll); o += ll; dt[o] = 0; }
            l += ll;
        }
        kmfree(d);
    }
    strlcpy(sens_detail, dt, sizeof sens_detail);
    if (strcmp(t, sens_txt)) {
        strlcpy(sens_txt, t, sizeof sens_txt);
        ui_mk("taskbar: sensors \"%s\"", sens_txt);
        dirty = 1;
    }
}

static int pp_plan = -1;
static uint64_t pp_next;
static const char *const pp_ids[3] = { "saver", "balanced", "performance" };
static const char *const pp_names[3] = { "Power saver", "Balanced", "Performance" };

static void pp_poll(uint64_t now)
{
    if (now < pp_next) return;
    pp_next = now + 2000;
    char *d = 0;
    size_t n;
    int p = -1;
    if (vfs_read_all("/proc/powerplan", (void **)&d, &n, 4096) == 0 && !strncmp(d, "plan ", 5))
        for (int i = 0; i < 3; i++) {
            size_t l = strlen(pp_ids[i]);
            if (!strncmp(d + 5, pp_ids[i], l) && (d[5 + l] == '\n' || !d[5 + l])) p = i;
        }
    if (d) kmfree(d);
    if (p != pp_plan) { pp_plan = p; dirty = 1; }
}

static void proc_write(const char *path, const char *s)
{
    int err = 0;
    vfs_file *f = vfs_open(path, O_WRONLY, 0, &err);
    if (!f) return;
    vfs_write(f, s, strlen(s));
    vfs_close(f);
}

static void pp_chosen(void *arg, int command, int index)
{
    (void)arg; (void)index;
    if (command < 1 || command > 3) return;
    proc_write("/proc/powerplan", pp_ids[command - 1]);
    pp_plan = command - 1;
    pp_next = wm_now() + 2000;
    dirty = 1;
    ui_mk("taskbar: power plan %s", pp_ids[command - 1]);
}

static void pp_menu(int bx)
{
    struct ui_menu_item it[3];
    memset(it, 0, sizeof it);
    for (int i = 0; i < 3; i++) {
        it[i].label = pp_names[i];
        it[i].command = i + 1;
        it[i].flags = i == pp_plan ? UI_MI_CHECKED : 0;
    }
    sh_menu_popup(bx, sh_work_h, it, 3, "Power plan", pp_chosen, 0, 190);
}

static void pp_paint(ui_gc *g, int x, int y, int w, int h)
{
    uint32_t on = pp_plan == 0 ? UI_ARGB(235, 0x3C, 0xC8, 0x78) : pp_plan == 2 ? UI_ARGB(235, 0xF0, 0xA8, 0x30) : lilac(235);
    int bw = 5, gap = 3, x0 = x + (w - (3 * bw + 2 * gap)) / 2, base = y + h / 2 + 8;
    for (int i = 0; i < 3; i++) {
        int bh = 6 + i * 5;
        ui_fill_round(g, x0 + i * (bw + gap), base - bh, bw, bh, 2, i <= pp_plan ? on : lilac(70));
    }
}

static const char *const sens_lvl_nm[3] = { "off", "low", "high" };

static int sens_offered(const char *list, const char *w)   /* a word of the module's list; none (an older module): the four modes */
{
    if (!list[0]) return strcmp(w, "manual") != 0 && strcmp(w, "off") != 0;
    size_t n = strlen(w);
    for (const char *p = list; (p = strstr(p, w)); p += n)
        if ((p == list || p[-1] == ' ') && (!p[n] || p[n] == ' ')) return 1;
    return 0;
}

static void sens_menu_cb(void *arg, int command, int index)
{
    (void)arg; (void)index;
    static const char *const modes[4] = { "auto", "quiet", "normal", "max" };
    char c[32];
    if (command >= 1 && command <= 4) ksnprintf(c, sizeof c, "fan %s\n", modes[command - 1]);
    else if (command >= 5 && command <= 7) ksnprintf(c, sizeof c, "fanlvl %s\n", sens_lvl_nm[command - 5]);
    else if (command >= 10 && command < 30) ksnprintf(c, sizeof c, "kbd %d\n", command - 10);
    else return;
    proc_write("/proc/sensors", c);
    sens_next = 0;
}

static void sens_menu(int x)
{
    static const char *const modes[4] = { "auto", "quiet", "normal", "max" };
    static const char *const labels[4] = { "Fans: Auto (BIOS)", "Fans: Quiet", "Fans: Normal", "Fans: Max" };
    static const char *const ml[3] = { "Fans: Manual, off", "Fans: Manual, low", "Fans: Manual, high" };
    static const char *const kl[3][4] = {
        { "Keyboard light: Off", "Keyboard light: On" },
        { "Keyboard light: Off", "Keyboard light: Low", "Keyboard light: High" },
        { "Keyboard light: Off", "Keyboard light: Low", "Keyboard light: Medium", "Keyboard light: High" } };
    int n = 0;
    if (sens_fan[0]) {
        for (int i = 0; i < 4; i++)
            if (sens_offered(sens_modes, modes[i]))
                sens_items[n++] = (struct ui_menu_item){ labels[i], 1 + i, 0, 0, !strcmp(sens_fan, modes[i]) ? UI_MI_CHECKED : 0, 0, 0 };
        if (sens_offered(sens_modes, "manual"))
            for (int l = 0; l < 3; l++)
                if (sens_offered(sens_lvls, sens_lvl_nm[l]))
                    sens_items[n++] = (struct ui_menu_item){ ml[l], 5 + l, 0, 0,
                                                             !strcmp(sens_fan, "manual") && !strcmp(sens_man, sens_lvl_nm[l]) ? UI_MI_CHECKED : 0, 0, 0 };
    }
    if (sens_kbd >= 0) {
        if (n) sens_items[n++] = (struct ui_menu_item){ 0, 0, 0, 0, 0, 0, 0 };
        int mx = sens_kbd_max < 1 ? 1 : sens_kbd_max > 3 ? 3 : sens_kbd_max;
        for (int l = 0; l <= mx; l++)
            sens_items[n++] = (struct ui_menu_item){ kl[mx - 1][l], 10 + l, 0, 0, l == sens_kbd ? UI_MI_CHECKED : 0, 0, 0 };
    }
    if (!n) return;
    sens_tip(0, 0);
    sh_menu_popup(x, sh_work_h, sens_items, n, sens_txt, sens_menu_cb, 0, 220);
}

/* ------------------------------------------------------------------ tooltips */
static struct ui_layer *tip_new(int x, int w, int h)
{
    struct ui_layer *l = wm_layer_new(LK_TIP, x, sh_work_h - h - 8, w, h, 0);
    if (!l) return 0;
    ui_gc g;
    wm_layer_gc(l, &g);
    ui_fill(&g, 0, 0, w, h, UI_HEX(0x193433));
    l->radius = 8;
    l->shadow = GFX_SH_SMALL;
    return l;
}

static void tip(int on)
{
    if (!on) { if (date_tip) { wm_layer_free(date_tip); date_tip = 0; } return; }
    if (date_tip || !sh_tray.date[0]) return;
    const struct font *f = ui_font(UI_FONT_SMALL);
    int w = ui_text_width(f, sh_tray.date, -1) + 24, h = f->line_h + 14;
    date_tip = tip_new(sh_scr_w - w - 8, w, h);
    if (!date_tip) return;
    ui_gc g;
    wm_layer_gc(date_tip, &g);
    ui_text(&g, f, 12, 7, sh_tray.date, -1, TB_TEXT);
    date_tip->visible = 1;
    wm_layer_damage(date_tip);
}

static void sens_tip(int on, int bx)
{
    if (!on || !sens_detail[0]) { if (sens_tip_l) { wm_layer_free(sens_tip_l); sens_tip_l = 0; } return; }
    if (sens_tip_l) return;
    const struct font *f = ui_font(UI_FONT_SMALL);
    int lines = 0, w = 0;
    for (const char *s = sens_detail; *s; ) {
        const char *e = strchr(s, '\n');
        int k = e ? (int)(e - s) : (int)strlen(s), tw = ui_text_width(f, s, k);
        if (tw > w) w = tw;
        lines++;
        s += k + (e ? 1 : 0);
    }
    w += 24;
    int h = lines * f->line_h + 14, x = bx + w > sh_scr_w - 8 ? sh_scr_w - 8 - w : bx;
    sens_tip_l = tip_new(x, w, h);
    if (!sens_tip_l) return;
    ui_gc g;
    wm_layer_gc(sens_tip_l, &g);
    int y = 7;
    for (const char *s = sens_detail; *s; y += f->line_h) {
        const char *e = strchr(s, '\n');
        int k = e ? (int)(e - s) : (int)strlen(s);
        ui_text(&g, f, 12, y, s, k, TB_TEXT);
        s += k + (e ? 1 : 0);
    }
    sens_tip_l->visible = 1;
    wm_layer_damage(sens_tip_l);
}

/* ------------------------------------------------------------------ layout */
/* a hidden window (the chat panel slid down) has no task button either */
static int on_taskbar(const struct sh_win *w)
{
    return !(w->flags & (UI_WIN_NO_TASKBAR | UI_WIN_DIALOG)) && !(w->state & SH_WIN_HIDDEN);
}

/* who records, over the tray's microphone */
static void mic_tip(int on, int bx)
{
    if (!on) { if (mic_tip_l) { wm_layer_free(mic_tip_l); mic_tip_l = 0; } return; }
    if (mic_tip_l) return;
    char who[80], b[120];
    vp_recorders(who, sizeof who);
    ksnprintf(b, sizeof b, "Microphone in use by %s", who[0] ? who : "a program");
    const struct font *f = ui_font(UI_FONT_SMALL);
    int w = ui_text_width(f, b, -1) + 24, h = f->line_h + 14, x = bx + w > sh_scr_w - 8 ? sh_scr_w - 8 - w : bx;
    if (!(mic_tip_l = tip_new(x, w, h))) return;
    ui_gc g;
    wm_layer_gc(mic_tip_l, &g);
    ui_text(&g, f, 12, 7, b, -1, TB_TEXT);
    mic_tip_l->visible = 1;
    wm_layer_damage(mic_tip_l);
}

static void layout(void)
{
    int W = sh_scr_w;
    nbtn = 0;
    int lw = TB_BTN_W + 8 + sh_nwidgets * (TB_BTN_W + TB_PAD);
    tb_piece[0] = (struct ui_rect){ 8, TB_PY, lw, TB_PH };
    btns[nbtn++] = (struct tbtn){ 1, 12, TB_BTN_W, -1, -1, sm_layer != 0 };
    int wx = 12 + TB_BTN_W + TB_PAD;
    for (int i = 0; i < sh_nwidgets; i++)
        btns[nbtn++] = (struct tbtn){ 10, wx + i * (TB_BTN_W + TB_PAD), TB_BTN_W, i, -1, 0 };
    int sw = sens_txt[0] ? ui_text_width(ui_font(UI_FONT_BODY), sens_txt, -1) + 20 : 0;
    int pw = pp_plan >= 0 ? 40 : 0;
    int upd = sh_tray.upd_badge;
    int bri = qs_has_bright() ? 40 : 0;             /* no backlight, no button */
    int mic = vp_recording() ? 40 : 0;              /* only while a program records */
    int rw = (upd ? 40 : 0) + mic + 40 + 40 + bri + pw + sw + 80 + 8, rx = W - 8 - rw, x = rx + 4;
    tb_piece[2] = (struct ui_rect){ rx, TB_PY, rw, TB_PH };
    if (upd) { btns[nbtn++] = (struct tbtn){ 7, x, 40, -1, -1, 0 }; x += 40; }
    if (mic) { btns[nbtn++] = (struct tbtn){ 12, x, 40, -1, -1, 0 }; x += 40; }
    btns[nbtn++] = (struct tbtn){ 4, x, 40, -1, -1, 0 };
    btns[nbtn++] = (struct tbtn){ 5, x + 40, 40, -1, -1, 0 };
    if (bri) { btns[nbtn++] = (struct tbtn){ 11, x + 80, bri, -1, -1, 0 }; x += bri; }
    if (pw) btns[nbtn++] = (struct tbtn){ 9, x + 80, pw, -1, -1, 0 };
    if (sw) btns[nbtn++] = (struct tbtn){ 8, x + 80 + pw, sw, -1, -1, 0 };
    btns[nbtn++] = (struct tbtn){ 6, x + 80 + pw + sw, 80, -1, -1, 0 };
    int c0 = nbtn, avail = rx - 12 - (8 + tb_piece[0].w + 12), tw = 8;
    for (int i = 0; i < sh_nwins && nbtn < BTN_MAX - 1; i++) {       /* a button with its title for every window */
        const struct sh_win *w = &sh_wins[i];
        if (!on_taskbar(w)) continue;
        if (tw + TB_WIN_W > avail) break;
        btns[nbtn++] = (struct tbtn){ 3, 0, TB_WIN_W, -1, i, (w->state & SH_WIN_FOCUSED) != 0 };
        tw += TB_WIN_W + TB_PAD;
    }
    tb_piece[1].w = 0;
    if (nbtn > c0) {
        tw += 8 - TB_PAD;
        int cx = (W - tw) / 2;
        tb_piece[1] = (struct ui_rect){ cx, TB_PY, tw, TB_PH };
        x = cx + 8;
        for (int i = c0; i < nbtn; i++) { btns[i].x = x; x += btns[i].w + TB_PAD; }
    }
}

static const char *btn_name(const struct tbtn *b)         /* for the log */
{
    switch (b->kind) {
    case 1: return "Start";
    case 3: return sh_log_title(&sh_wins[b->win]);
    case 4: return "Network";
    case 5: return "Volume";
    case 7: return "Software Update";
    case 11: return "Brightness";
    case 12: return "Microphone";
    case 8: return "Sensors";
    case 9: return "Power plan";
    case 10: return sh_widgets[b->app].label[0] ? sh_widgets[b->app].label : "Widget";
    default: return "Clock";
    }
}

static void report(int log)
{
    struct sh_btnrec r[BTN_MAX];
    int n = 0;
    for (int i = 0; i < nbtn; i++) {
        const struct tbtn *b = &btns[i];
        if (log) ui_mk("taskbar: button \"%s\" %d,%d,%d,%d", btn_name(b), b->x, sh_work_h + TB_BY, b->w, TB_BH);
        if (b->kind > 3) continue;
        uint32_t key = b->kind == 3 ? sh_wins[b->win].id : 0;
        r[n++] = (struct sh_btnrec){ (uint32_t)b->kind, key, b->x, sh_work_h + TB_BY, b->w, TB_BH };
    }
    sh_buttons(r, n);
}

/* ------------------------------------------------------------------ paint */
static void wifi_paint(ui_gc *g, int x, int y, int sig)
{
    int lit = sig >= -55 ? 4 : sig >= -67 ? 3 : sig >= -75 ? 2 : 1;
    for (int i = 0; i < 4; i++) {
        int h = 6 + i * 5;
        ui_fill_round(g, x + 2 + i * 6, y + 22 - h, 4, h, 1, i < lit ? TB_TEXT : lilac(70));
    }
}

static void update_paint(ui_gc *g, int x, int y, int w, int h, int badge)   /* update_app.c's tray icon */
{
    int cx = x + w / 2, cy = y + h / 2;
    ui_frame_round(g, cx - 11, cy - 11, 22, 22, 11, 2, lilac(230));
    ui_fill(g, cx - 1, cy - 6, 3, 7, lilac(230));
    for (int i = 0; i < 4; i++) ui_fill(g, cx - 4 + i, cy + 1 + i, 9 - 2 * i, 1, lilac(230));
    ui_fill_round(g, cx + 5, cy - 12, 9, 9, 4, badge == 2 ? UI_HEX(0xF0506E) : ui_color_of(UI_C_ACCENT));
}

static void paint(void)
{
    if (!tb_layer) return;
    ui_gc g;
    wm_layer_gc(tb_layer, &g);
    int W = tb_layer->w, H = UI_TB_H;
    gfx_clear(&g, 0, 0, W, H, 0);
    for (int i = 0; i < 3; i++) {
        struct ui_rect *p = &tb_piece[i];
        if (!p->w) continue;
        ui_fill_round(&g, p->x, p->y, p->w, p->h, 14, UI_ARGB(224, 0x08, 0x1A, 0x19));
        ui_frame_round(&g, p->x, p->y, p->w, p->h, 14, 1, UI_ARGB(46, 255, 255, 255));
    }
    H = TB_BY + TB_BH + 4;
    const struct font *f = ui_font(UI_FONT_BODY);
    for (int i = 0; i < nbtn; i++) {
        struct tbtn *b = &btns[i];
        int x = b->x, y = TB_BY, w = b->w, h = TB_BH;
        int hv = i == hot, pr = i == pressed && hv;
        if (b->active) ui_fill_round(&g, x, y, w, h, 10, UI_ARGB(48, 255, 255, 255));
        else if (hv) ui_fill_round(&g, x, y, w, h, 10, UI_ARGB(pr ? 40 : 26, 255, 255, 255));
        switch (b->kind) {
        case 1:
            if (b->active) ui_fill_round(&g, x, y, w, h, 10, gfx_alpha(ui_cur_theme.accent, 150));
            ui_icon(&g, ICON_X_LOGO, 32, x + (w - 32) / 2, y + (h - 32) / 2);
            break;
        case 3: {
            const struct sh_win *win = &sh_wins[b->win];
            if (win->state & SH_WIN_GHOST) sh_spinner(&g, x + 22, y + h / 2, 9, TB_TEXT);
            else sh_win_icon(&g, win, 24, x + 10, y + (h - 24) / 2);
            struct ui_rect tr = { x + 42, y, w - 52, h };
            ui_text_box(&g, f, tr, win->title, (win->state & SH_WIN_MIN) ? lilac(170) : TB_TEXT,
                        UI_VALIGN_MIDDLE | UI_TEXT_ELLIPSIS);
            int uw = b->active ? 40 : 16;
            ui_fill_round(&g, x + (w - uw) / 2, H - 6, uw, 3, 1, b->active ? ui_cur_theme.accent : UI_ARGB(160, 255, 255, 255));
            break;
        }
        case 4: {
            int s = sh_tray.net, ws = sh_tray.wifi;
            if (ws && !sh_tray.wired_up) wifi_paint(&g, x + 8, y + (h - 24) / 2, ws);
            else if (s == 2) ui_icon(&g, UI_ICON_NETWORK, 24, x + 8, y + (h - 24) / 2);
            else gfx_icon_tint(&g, UI_ICON_NETWORK, 24, x + 8, y + (h - 24) / 2, lilac(s ? 150 : 90));
            break;
        }
        case 5: {
            int on = sh_tray.sound_ready && !sh_tray.muted;
            gfx_icon_tint(&g, UI_ICON_VOLUME, 24, x + 8, y + (h - 24) / 2 - 2, on ? TB_TEXT : lilac(120));
            if (!on) ui_line(&g, x + 10, y + h - 14, x + 30, y + 10, UI_ARGB(200, 0xF0, 0x50, 0x6E));
            if (sh_lv.known && sh_lv.ready) {       /* the level, a thin meter under the speaker */
                int mw = 24, fw = on ? mw * sh_lv.vol / 100 : 0;
                ui_fill_round(&g, x + 8, H - 7, mw, 3, 1, lilac(60));
                if (fw > 0) ui_fill_round(&g, x + 8, H - 7, fw, 3, 1, on ? ui_cur_theme.accent : lilac(120));
            }
            if (qs_is_open() == QS_VOLUME) ui_fill_round(&g, x, y, w, h, 10, UI_ARGB(40, 255, 255, 255));
            break;
        }
        case 12:                            /* a program records */
            qs_mic(&g, x + 8, y + (h - 24) / 2, TB_TEXT, 0);
            ui_fill_round(&g, x + 27, y + 5, 7, 7, 3, UI_HEX(0xF0506E));
            break;
        case 11: {                          /* the sun and its own thin meter */
            qs_sun(&g, x + 8, y + (h - 24) / 2 - 2, TB_TEXT);
            int fw = 24 * sh_lv.bright / 100;
            ui_fill_round(&g, x + 8, H - 7, 24, 3, 1, lilac(60));
            if (fw > 0) ui_fill_round(&g, x + 8, H - 7, fw, 3, 1, ui_cur_theme.accent);
            if (qs_is_open() == QS_BRIGHT) ui_fill_round(&g, x, y, w, h, 10, UI_ARGB(40, 255, 255, 255));
            break;
        }
        case 7: update_paint(&g, x, y, w, h, sh_tray.upd_badge); break;
        case 10: {                          /* an addon widget: a chat bubble */
            int bx = x + 12, bw = w - 24, by = y + (h - 20) / 2, bh = 18;
            ui_fill_round(&g, bx, by, bw, bh, 6, TB_TEXT);
            ui_fill_round(&g, bx + 5, by + bh - 3, 8, 6, 2, TB_TEXT);
            break;
        }
        case 9: pp_paint(&g, x, y, w, h); break;
        case 8: {
            int tw = ui_text_width(f, sens_txt, -1);
            ui_text(&g, f, x + (w - tw) / 2, y + (h - f->line_h) / 2, sens_txt, -1, lilac(210));
            break;
        }
        case 6: {
            int tw = ui_text_width(f, sh_tray.clock, -1);
            ui_text(&g, f, x + (w - tw) / 2, y + (h - f->line_h) / 2, sh_tray.clock, -1, TB_TEXT);
            break;
        }
        }
    }
    wm_layer_damage(tb_layer);
}

void tb_repaint(void) { dirty = 1; tb_tick(); }

void tb_tick(void)
{
    if (!tb_layer) return;
    uint64_t now = wm_now();
    sens_poll(now);
    pp_poll(now);
    if (strcmp(clock_was, sh_tray.clock)) {
        strlcpy(clock_was, sh_tray.clock, sizeof clock_was);
        if (clock_was[0]) ui_mk("taskbar: clock \"%s\"", clock_was);
        dirty = 1;
    }
    static uint64_t spin;
    if (now - spin >= 90) {
        int ghosts = 0;
        for (int i = 0; i < sh_nwins; i++) ghosts |= (sh_wins[i].state & SH_WIN_GHOST) != 0;
        if (ghosts) { spin = now; dirty = 1; }
    }
    if (!dirty) return;
    struct tbtn old[BTN_MAX];
    int on = nbtn;
    memcpy(old, btns, sizeof btns);
    dirty = 0;
    layout();
    int changed = on != nbtn;
    for (int i = 0; i < nbtn && !changed; i++)
        changed = old[i].kind != btns[i].kind || old[i].x != btns[i].x || old[i].win != btns[i].win || old[i].app != btns[i].app
                  || (btns[i].kind == 3 && old[i].win >= 0 && sh_wins[old[i].win].id != sh_wins[btns[i].win].id);
    if (changed) report(1);
    paint();
}

void tb_init(void)
{
    tb_layer = wm_layer_new(LK_TASKBAR, 0, sh_work_h, sh_scr_w, UI_TB_H, 1);
    if (!tb_layer) { klog(KLOG_ERR, "dv-shell: no taskbar layer"); return; }
    tb_layer->visible = 1;
    sens_poll(wm_now());
    pp_poll(wm_now());
    strlcpy(clock_was, sh_tray.clock, sizeof clock_was);
    ui_mk("taskbar: clock \"%s\"", clock_was);
    layout();
    report(1);
    paint();
    dirty = 0;
}

/* ------------------------------------------------------------------ mouse */
int tb_on_quick(int x)
{
    for (int i = 0; i < nbtn; i++) if ((btns[i].kind == 5 || btns[i].kind == 11 || btns[i].kind == 12) && x >= btns[i].x && x < btns[i].x + btns[i].w) return 1;
    return 0;
}

static void click(struct tbtn *b)
{
    ui_mk("taskbar: click \"%s\"", btn_name(b));
    if (b->kind != 5 && b->kind != 11 && b->kind != 12) qs_close();
    switch (b->kind) {
    case 1: sm_toggle(); break;
    case 3: if (b->win >= 0) sh_activate(sh_wins[b->win].id, 0); break;
    case 4: sh_request(SHQ_SETTINGS, "network", 8); break;
    case 5:                                         /* the volume popup; an older kernel: mute */
        if (sh_lv.known) qs_toggle(QS_VOLUME, b->x + b->w / 2);
        else sh_request(SHQ_MUTE, 0, 0);
        break;
    case 11: qs_toggle(QS_BRIGHT, b->x + b->w / 2); break;
    case 12: qs_toggle(QS_VOLUME, b->x + b->w / 2); break;
    case 6: tip(!date_tip); break;
    case 9: pp_menu(b->x); break;
    case 8: if (sens_fan[0] || sens_kbd >= 0) sens_menu(b->x); else sens_tip(!sens_tip_l, b->x); break;
    case 7: sh_request(SHQ_UPDATES, 0, 0); break;
    case 10: sh_request(SHQ_WIDGET, sh_widgets[b->app].app, 48); break;
    }
}

static void set_hot(int h)
{
    if (h == hot) return;
    hot = h;
    dirty = 1;
    tip(h >= 0 && btns[h].kind == 6);
    sens_tip(h >= 0 && btns[h].kind == 8, h >= 0 ? btns[h].x : 0);
    mic_tip(h >= 0 && btns[h].kind == 12, h >= 0 ? btns[h].x : 0);
}

void tb_leave(void) { pressed = -1; set_hot(-1); }

int tb_mouse(const struct input_event *ev, int x, int y)
{
    int h = -1;
    if (y >= sh_work_h)
        for (int i = 0; i < nbtn; i++) if (x >= btns[i].x && x < btns[i].x + btns[i].w) h = i;
    set_hot(h);
    if (!ev) return 0;
    if (ev->mouse.wheel && h >= 0 && btns[h].kind == 5) qs_wheel_volume(ev->mouse.wheel);
    if (ev->mouse.wheel && h >= 0 && btns[h].kind == 11) qs_wheel_bright(ev->mouse.wheel);
    if ((ev->mouse.changed & ev->mouse.buttons & INPUT_BTN_MIDDLE) && h >= 0 && btns[h].kind == 5) qs_mute();
    uint8_t down = ev->mouse.changed & ev->mouse.buttons & INPUT_BTN_LEFT, up = ev->mouse.changed & ~ev->mouse.buttons & INPUT_BTN_LEFT;
    if (down) { pressed = h; dirty = 1; }
    if (up) {
        int p = pressed;
        pressed = -1;
        dirty = 1;
        if (p >= 0 && p == h) click(&btns[p]);
    }
    return 1;
}

/* ================================================================== start menu */
static char query[48];
static int qlen;
struct sitem { int kind; int app; struct ui_rect r; };   /* kind 1 app, 2 restart, 3 shut down, 4 more restarts, 5 into Recovery, 6 cancel */
static int sm_more;                                       /* the footer shows "Restart into Recovery" */
static const char *sm_kname(int k) { return k == 2 ? "Restart" : k == 3 ? "Shut down" : k == 4 ? "More ways to restart" : k == 5 ? "Restart into Recovery" : "Cancel"; }
static struct sitem items[160];
static int nitems, sm_hot = -1, sm_sel;

/* the apps scroll between the search box and the bottom row: wheel, a drag of the
 * content (touchscreen) or of the bar, PgUp/PgDn/Home/End and the arrows */
#define SM_TOP 70
#define SM_BAR 18                       /* the bar's grab strip at the right edge */
static int sm_off, sm_max;              /* scrolled by, at most */
static int sm_press, sm_py, sm_poff, sm_panned;   /* 1 content, 2 bar; where the button went down */
static struct sitem sm_down;            /* what it went down on: letting go elsewhere starts nothing */
int sm_holds(void) { return sm_layer && sm_press; }     /* a drag goes on outside the menu (wm_grab_sync) */
static int sm_view_h(void) { return sm_layer->h - 65 - SM_TOP; }
static int sm_thumb_h(void)
{
    int v = sm_view_h(), t = v * v / (v + sm_max);
    return t < 40 ? 40 : t;
}
static int sm_thumb_y(void) { return SM_TOP + (sm_max ? (sm_view_h() - sm_thumb_h()) * sm_off / sm_max : 0); }
static int sm_in_view(const struct sitem *it, int ly)
{
    return it->kind != 1 || (ly >= SM_TOP && ly < SM_TOP + sm_view_h());
}

int sm_is_open(void) { return sm_layer != 0; }

static int app_matches(const struct sh_app *a)
{
    if (!qlen) return 1;
    const char *fields[3] = { a->name, a->id, a->cat };
    for (int k = 0; k < 3; k++)
        for (const char *s = fields[k]; *s; s++) if (!strncasecmp(s, query, (size_t)qlen)) return 1;
    return 0;
}

static void add_item(int kind, int app, int x, int y, int w, int h)
{
    if (nitems >= (int)(sizeof items / sizeof items[0])) return;
    items[nitems].kind = kind;
    items[nitems].app = app;
    items[nitems].r = (struct ui_rect){ x, y, w, h };
    nitems++;
}

static void sm_paint(void)
{
    ui_gc g;
    wm_layer_gc(sm_layer, &g);
    int W = sm_layer->w, H = sm_layer->h, end;
    struct ui_rect whole = g.clip;
    const struct font *f = ui_font(UI_FONT_BODY), *fs = ui_font(UI_FONT_SMALL), *fb = ui_font(UI_FONT_BOLD);
    ui_color text = ui_color_of(UI_C_TEXT), dim = ui_color_of(UI_C_TEXT_DIM);
    ui_fill(&g, 0, 0, W, H, ui_color_of(UI_C_WINDOW));
    ui_gradient(&g, 0, 0, W, 120, gfx_alpha(ui_cur_theme.accent, 40), gfx_alpha(ui_cur_theme.accent, 0));
    ui_frame_round(&g, 0, 0, W, H, UI_START_R, 1, ui_color_of(UI_C_BORDER));
    ui_fill_round(&g, 20, 20, W - 40, 40, 10, ui_color_of(UI_C_SURFACE));
    ui_frame_round(&g, 18, 18, W - 36, 44, 12, 2, ui_cur_theme.accent);
    gfx_icon_tint(&g, ICON_X_SEARCH, 16, 34, 32, dim);
    int ty = 20 + (40 - f->line_h) / 2;
    if (qlen) {
        int ex = ui_text(&g, f, 60, ty, query, qlen, text);
        ui_fill(&g, ex + 1, ty + 1, 2, f->line_h - 2, ui_cur_theme.accent);
    } else {
        ui_text(&g, f, 60, ty, "Type to search apps", -1, dim);
        ui_fill(&g, 60, ty + 1, 2, f->line_h - 2, ui_cur_theme.accent);
    }
    nitems = 0;
    int n = sh_napps;
    gfx_gc_clip(&g, 0, SM_TOP, W, sm_view_h());
    if (!qlen) {
        ui_text(&g, fb, 24, 76 - sm_off, "Pinned", -1, text);
        int k = 0;
        for (int pass = 0; pass < 2 && k < 12; pass++) {
            for (int i = 0; i < n && k < 12; i++) {
                const struct sh_app *a = &sh_apps[i];
                int mp = (a->flags & SH_APP_MANIFEST) && !(a->flags & SH_APP_BUILTIN) && (a->flags & SH_APP_SPINNED);
                if (mp != (pass == 0)) continue;
                if (!sh_app_listed(a) && !mp) continue;
                add_item(1, i, 20 + (k % 4) * 120, 102 - sm_off + (k / 4) * 100, 120, 96);
                k++;
            }
        }
        int y = 112 - sm_off + (k + 3) / 4 * 100;
        ui_text(&g, fb, 24, y, "All apps", -1, text);
        y += 28;
        static const char *const cats[] = { "System", "Accessories", "Internet", "Development", "Settings" };
        for (int c = 0; c <= 5; c++) {
            int head = 0;
            for (int i = 0; i < n; i++) {
                const struct sh_app *a = &sh_apps[i];
                if (!sh_app_listed(a)) continue;
                const char *cat = a->cat[0] ? a->cat : "Other";
                int known = 0;
                for (int q = 0; q < 5; q++) known |= !strcmp(cat, cats[q]);
                if (c < 5 ? strcmp(cat, cats[c]) : known) continue;
                if (!head) { ui_text(&g, fs, 28, y + 2, c < 5 ? cats[c] : "Other", -1, dim); y += fs->line_h + 6; head = 1; }
                add_item(1, i, 20, y, W - 40, 32);
                y += 34;
            }
        }
        end = y;
    } else {
        int y = 80 - sm_off, any = 0;
        for (int i = 0; i < n; i++) {
            const struct sh_app *a = &sh_apps[i];
            if (!sh_app_listed(a) || !app_matches(a)) continue;
            add_item(1, i, 20, y, W - 40, 44);
            y += 48;
            any = 1;
        }
        if (!any) ui_text(&g, f, 28, 92, "No apps match", -1, dim);
        end = y;
    }
    g.clip = whole;
    sm_max = end + sm_off + 6 - (SM_TOP + sm_view_h());
    if (sm_max < 0) sm_max = 0;
    if (sm_off > sm_max) { sm_off = sm_max; sm_paint(); return; }   /* fewer apps than before */
    if (sm_max) {
        int on = sm_press == 2;
        ui_fill_round(&g, W - 12, SM_TOP, 6, sm_view_h(), 3, gfx_alpha(text, 16));
        ui_fill_round(&g, W - 12, sm_thumb_y(), 6, sm_thumb_h(), 3, on ? ui_cur_theme.accent : gfx_alpha(text, 90));
    }
    ui_fill(&g, 0, H - 64, W, 1, ui_color_of(UI_C_BORDER));
    ui_icon(&g, ICON_X_LOGO, 24, 22, H - 44);
    ui_text(&g, fb, 54, H - 32 - fb->line_h / 2, "DeviOS", -1, text);
    if (sm_more) {
        add_item(5, -1, W - 20 - 212 - 8 - 90, H - 50, 212, 36);
        add_item(6, -1, W - 20 - 90, H - 50, 90, 36);
    } else {
        struct vfs_stat st;
        if (!vfs_stat("/usr/bin/dv-recovery", &st)) add_item(4, -1, W - 20 - 2 * 116 - 8 - 34, H - 50, 30, 36);
        add_item(2, -1, W - 20 - 2 * 116 - 8, H - 50, 116, 36);
        add_item(3, -1, W - 20 - 116, H - 50, 116, 36);
    }
    int nsearch = 0;
    for (int i = 0; i < nitems; i++) if (items[i].kind == 1) nsearch++;
    if (sm_sel >= nsearch) sm_sel = nsearch ? nsearch - 1 : 0;
    int app_k = 0;
    for (int i = 0; i < nitems; i++) {
        struct sitem *it = &items[i];
        struct ui_rect r = it->r;
        int hl = i == sm_hot || (qlen && it->kind == 1 && app_k == sm_sel);
        if (it->kind == 1) {
            const struct sh_app *a = &sh_apps[it->app];
            if (r.y + r.h <= SM_TOP || r.y >= SM_TOP + sm_view_h()) { app_k++; continue; }
            gfx_gc_clip(&g, 0, SM_TOP, W, sm_view_h());
            if (hl) ui_fill_round(&g, r.x, r.y, r.w, r.h, 10, qlen && app_k == sm_sel ? gfx_alpha(ui_cur_theme.accent, 110) : gfx_alpha(text, 26));
            if (r.h == 96) {
                sh_app_icon(&g, a, 48, r.x + (r.w - 48) / 2, r.y + 10);
                struct ui_rect tr = { r.x + 4, r.y + 64, r.w - 8, fs->line_h };
                ui_text_box(&g, fs, tr, a->name, text, UI_ALIGN_CENTER | UI_TEXT_ELLIPSIS);
            } else if (r.h == 44) {
                sh_app_icon(&g, a, 32, r.x + 10, r.y + 6);
                ui_text(&g, f, r.x + 54, r.y + 4, a->name, -1, text);
                ui_text(&g, fs, r.x + 54, r.y + 4 + f->line_h, a->cat, -1, dim);
            } else {
                sh_app_icon(&g, a, 24, r.x + 8, r.y + 4);
                ui_text(&g, f, r.x + 44, r.y + (r.h - f->line_h) / 2, a->name, -1, text);
            }
            app_k++;
            g.clip = whole;
        } else {
            ui_fill_round(&g, r.x, r.y, r.w, r.h, 8, hl ? gfx_alpha(text, 34) : ui_color_of(UI_C_RAISED));
            if (it->kind == 4) {                        /* a small arrow */
                for (int k = 0; k < 6; k++) ui_fill(&g, r.x + r.w / 2 - 6 + k, r.y + 15 + k, 12 - 2 * k, 1, text);
                continue;
            }
            if (it->kind == 6) { ui_text(&g, f, r.x + (r.w - ui_text_width(f, "Cancel", -1)) / 2, r.y + (r.h - f->line_h) / 2, "Cancel", -1, text); continue; }
            gfx_icon_tint(&g, it->kind != 3 ? ICON_X_RESTART : ICON_X_POWER, 16, r.x + 12, r.y + 10, it->kind == 3 ? UI_HEX(0xF0506E) : text);
            ui_text(&g, f, r.x + 36, r.y + (r.h - f->line_h) / 2, sm_kname(it->kind), -1, text);
        }
    }
    wm_layer_damage(sm_layer);
}

static void sm_log(void)
{
    for (int i = 0; i < nitems; i++) {
        struct sitem *it = &items[i];
        if (!sm_in_view(it, it->r.y + it->r.h / 2)) continue;       /* scrolled out of sight */
        const char *name = it->kind == 1 ? sh_apps[it->app].name : sm_kname(it->kind);
        ui_mk("ui: menu \"Start\" \"%s\" %d,%d,%d,%d", name, sm_layer->x + it->r.x, sm_layer->y + it->r.y, it->r.w, it->r.h);
    }
}

static void sm_scroll_to(int off)
{
    off = off < 0 ? 0 : off > sm_max ? sm_max : off;
    if (off == sm_off) return;
    sm_off = off;
    sm_hot = -1;
    sm_paint();
}

static void sm_scroll_log(void)
{
    ui_mk("start: scroll %d of %d", sm_off, sm_max);
    sm_log();
}

/* the menu keeps its layer from the start on, hidden while it is closed: it opens however
 * short memory is.  The compositor hides it when it has faded; sm_tick says so to the kernel, which
 * tells a new compositor what there is. */
static struct ui_layer *sm_kept;
static uint64_t sm_hide_at;

static int sm_height(void) { return UI_START_H < sh_work_h - 16 ? UI_START_H : sh_work_h - 16; }     /* a low screen */
void sm_prepare(void)
{
    int H = sm_height();
    if (sm_kept && sm_kept->h != H) { wm_layer_free(sm_kept); sm_kept = 0; }
    if (!sm_kept) sm_kept = wm_layer_new(LK_START, 8, sh_work_h - 8 - H, UI_START_W, H, 0);
}
void sm_tick(void)
{
    if (!sm_hide_at || wm_now() < sm_hide_at) return;
    sm_hide_at = 0;
    if (sm_kept) wm_layer_show(sm_kept, 0);
}

static void sm_open(void)
{
    int H = sm_height();
    int x = 8, y = sh_work_h - 8 - H;
    sm_prepare();
    sm_layer = sm_kept;
    if (!sm_layer) return;
    sm_kept = 0;
    sm_hide_at = 0;
    sm_layer->radius = UI_START_R;
    sm_layer->shadow = GFX_SH_ACTIVE;
    sm_layer->visible = 1;
    qlen = 0;
    query[0] = 0;
    sm_hot = -1;
    sm_sel = 0;
    sm_off = sm_press = sm_panned = sm_more = 0;
    sm_paint();
    wm_layer_raise(sm_layer);
    struct ui_rect to = { x, y, UI_START_W, H }, from = { x, y + 16, UI_START_W, H };
    wm_layer_animate(sm_layer, AN_FADE_IN, wm_anim_ms(120), from, to, 0, 256, 0);
    sh_simple(SHQ_STARTST, 1);
    ui_mk("start: menu open");
    if (sm_max) ui_mk("start: scroll 0 of %d", sm_max);
    sm_log();
    dirty = 1;
}

void sm_close(void)
{
    if (!sm_layer) return;
    struct ui_layer *l = sm_layer;
    sm_layer = 0;
    sm_press = 0;
    wm_grab_sync();
    struct ui_rect from = { l->x, l->y, l->w, l->h }, to = { l->x, l->y + 16, l->w, l->h };
    wm_layer_animate(l, AN_FADE_OUT, wm_anim_ms(100), from, to, 256, 0, wm_layer_hide_after);
    sm_kept = l;
    sm_hide_at = wm_now() + 1000;
    sh_simple(SHQ_STARTST, 0);
    ui_mk("start: menu closed");
    dirty = 1;
}

void sm_toggle(void)
{
    if (sm_layer) sm_close();
    else sm_open();
}

static void sm_activate(struct sitem *it)
{
    if (it->kind == 1) {
        ui_mk("start: item \"%s\"", sh_apps[it->app].name);
        char id[48];
        strlcpy(id, sh_apps[it->app].id, sizeof id);
        sm_close();
        sh_launch(id, 0);
        return;
    }
    if (it->kind == 4 || it->kind == 6) { sm_more = it->kind == 4; sm_hot = -1; sm_paint(); sm_log(); return; }
    if (it->kind == 5) {                    /* the next start is Recovery (kernel/recovery.c) */
        vfs_mkdir_p("/var/lib/devios/recovery", 0755);
        int e = vfs_write_all("/var/lib/devios/recovery/want", "recovery", 8);
        ui_mk("start: power recovery (%d)", e);
        sm_close();
        if (!e) sh_simple(SHQ_POWER, 1);
        return;
    }
    ui_mk("start: power %s", it->kind == 2 ? "restart" : "off");
    sm_close();
    sh_simple(SHQ_POWER, it->kind == 2);
}

static void sm_search_changed(void)
{
    sm_sel = 0;
    sm_hot = -1;
    sm_off = 0;
    sm_paint();
    int n = 0;
    for (int i = 0; i < nitems; i++) n += items[i].kind == 1;
    ui_mk("start: filter \"%s\" %d match%s", query, n, n == 1 ? "" : "es");
    sm_log();
}

void sm_key(const struct input_key *k)
{
    if (!sm_layer || !k->down) return;
    int napps = 0;
    for (int i = 0; i < nitems; i++) napps += items[i].kind == 1;
    switch (k->code) {
    case KEY_ESC: sm_close(); return;
    case KEY_BACKSPACE:
        if (qlen) { while (qlen > 0 && (query[qlen - 1] & 0xC0) == 0x80) qlen--; if (qlen) qlen--; query[qlen] = 0; sm_search_changed(); }
        return;
    case KEY_DOWN: case KEY_UP: {
        int d = k->code == KEY_DOWN ? 1 : -1, k2 = 0;
        if (!qlen) { sm_scroll_to(sm_off + d * 68); sm_scroll_log(); return; }
        if (sm_sel + d >= 0 && sm_sel + d < napps) sm_sel += d;
        sm_paint();
        for (int i = 0; i < nitems; i++)            /* keep the chosen one in sight */
            if (items[i].kind == 1 && k2++ == sm_sel) {
                struct ui_rect r = items[i].r;
                if (r.y < SM_TOP) sm_scroll_to(sm_off - (SM_TOP - r.y) - 6);
                else if (r.y + r.h > SM_TOP + sm_view_h()) sm_scroll_to(sm_off + r.y + r.h - SM_TOP - sm_view_h() + 6);
                return;
            }
        return;
    }
    case KEY_PAGEDOWN: sm_scroll_to(sm_off + sm_view_h() - 40); sm_scroll_log(); return;
    case KEY_PAGEUP: sm_scroll_to(sm_off - sm_view_h() + 40); sm_scroll_log(); return;
    case KEY_HOME: sm_scroll_to(0); sm_scroll_log(); return;
    case KEY_END: sm_scroll_to(sm_max); sm_scroll_log(); return;
    case KEY_ENTER: case KEY_KPENTER: {
        int k2 = 0;
        for (int i = 0; i < nitems; i++) if (items[i].kind == 1 && k2++ == sm_sel) { sm_activate(&items[i]); return; }
        return;
    }
    }
    if (k->ch >= 32 && k->ch < 0x7F && !(k->mods & (MOD_CTRL | MOD_ALT)) && qlen < (int)sizeof query - 2) {
        query[qlen++] = (char)k->ch;
        query[qlen] = 0;
        sm_search_changed();
    }
}

int sm_mouse(const struct input_event *ev, int x, int y)
{
    if (!sm_layer) return 0;
    int lx = x - sm_layer->x, ly = y - sm_layer->y, h = -1, up = 0, down = 0, panned = 0, bar = 0;
    if (ev) {
        int held = ev->mouse.buttons & INPUT_BTN_LEFT, chg = ev->mouse.changed & INPUT_BTN_LEFT;
        up = chg && !held;
        if (ev->mouse.wheel) { sm_scroll_to(sm_off - ev->mouse.wheel * 68); sm_scroll_log(); }
        if (chg && held) {
            down = 1;
            int inv = ly >= SM_TOP && ly < SM_TOP + sm_view_h();
            sm_press = !inv || !sm_max ? 0 : lx >= sm_layer->w - SM_BAR ? 2 : 1;
            sm_panned = 0;
            if (sm_press == 2 && (ly < sm_thumb_y() || ly >= sm_thumb_y() + sm_thumb_h()))   /* beside the thumb: go there */
                sm_scroll_to((ly - SM_TOP - sm_thumb_h() / 2) * sm_max / (sm_view_h() - sm_thumb_h()));
            sm_py = ly;
            sm_poff = sm_off;
            if (sm_press == 2) sm_paint();
        }
        if (sm_press == 1 && (held || up)) {
            if (ly - sm_py > 10 || sm_py - ly > 10) sm_panned = 1;      /* a drag, not a click */
            if (sm_panned) sm_scroll_to(sm_poff - (ly - sm_py));
        } else if (sm_press == 2 && (held || up) && sm_view_h() > sm_thumb_h())
            sm_scroll_to(sm_poff + (ly - sm_py) * sm_max / (sm_view_h() - sm_thumb_h()));
        panned = sm_panned;
        bar = sm_press == 2;
        if (!held && sm_press) {
            sm_press = sm_panned = 0;
            if (bar) sm_paint();
            if (panned || bar) sm_scroll_log();
        }
        wm_grab_sync();
    }
    if (!panned && !bar)
        for (int i = 0; i < nitems; i++) if (ui_rect_hit(&items[i].r, lx, ly) && sm_in_view(&items[i], ly)) h = i;
    if (h != sm_hot) { sm_hot = h; sm_paint(); }
    if (down) sm_down = h >= 0 ? items[h] : (struct sitem){ 0 };
    if (up && h >= 0 && items[h].kind == sm_down.kind && items[h].app == sm_down.app) sm_activate(&items[h]);
    return 1;
}
