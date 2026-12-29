/* sh_taskbar.c -- dv-shell's taskbar and Start menu (stage 2):
 * kernel/taskbar.c's, moved to ring 3.  The same three floating pieces (Start
 * and the addon widgets on the left, the open apps in the centre, the tray on
 * the right), the same Start menu (search, pinned grid, apps by category,
 * Restart / Shut down) and the same markers, drawn from the mirrors dv_shell.c
 * keeps of the kernel's apps, windows, widgets and tray.  A click becomes a
 * request (launch, activate a window, the widget's app, Settings, mute, the
 * update toast, power); the sensors and the power plan are read from /proc
 * here, as the kernel did.
 * Screens: while another computer watches this screen (dv-screend writes /run/devios/screens-watch,
 * "shown NAME" / "used NAME" a line), a teal monitor in the tray says so; its tip names the computer, and a click asks
 * "Stop sharing?", which writes on=0 into /etc/devios/screend.conf (dv-screend cuts the viewer off within 2 s).  The names
 * are only drawn, never logged: menus log their words, so the question does not name the computer. */
#include "sh.h"
#include "vfs.h"
#include "../login/accounts.h"     /* the account on the screen: its name in the footer */
#include "../login/login_auth.h"   /* la_ask: lock, sign out, switch account */
#include "../login/login_pic.h"    /* the account's round picture beside its name */
#include "../login/simple.h"       /* assistant=chat: the Help chat beside Start */
#include "../login/simple.h"       /* the Simple desktop's tiles (sh_home.c) */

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
                                    8 sensors, 9 power plan, 10 widget, 11 brightness, 12 microphone, 13 DeviBuilder,
                                    14 Home (the Simple desktop), 15 Screens (another computer watches) */
    int x, w;
    int app;                     /* widget index (kind 10) */
    int win;                     /* index in sh_wins (kind 3), -1 none */
    int active;
};
static struct tbtn btns[BTN_MAX];
static int nbtn, hot = -1, pressed = -1;
static int dirty = 1;
static struct ui_rect tb_piece[3];
static struct ui_layer *date_tip, *sens_tip_l, *mic_tip_l, *db_tip_l, *scr_tip_l;
static char clock_was[16];

static const uint32_t TB_TEXT = 0xFFE6FAF9u;
static ui_color lilac(int a) { return UI_TINT_A(UI_T_LIGHT, a); }    /* appearance: from the accent */

void tb_dirty(void) { dirty = 1; }

/* ------------------------------------------------------------------ Screens: another computer watches */
#define SCR_WATCH "/run/devios/screens-watch"
#define SCR_CONF  "/etc/devios/screend.conf"
#define SCR_NAME  32
static struct { int n, used[2]; char name[2][SCR_NAME]; } scr_w;
static uint64_t scr_next;

static int scr_name_ok(const char *s, size_t n)          /* [A-Za-z0-9._-], 1..31, not starting with '.' */
{
    if (!n || n >= SCR_NAME || s[0] == '.') return 0;
    for (size_t i = 0; i < n; i++) {
        char c = s[i];
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '.' || c == '_' || c == '-')) return 0;
    }
    return 1;
}

/* once a second: who watches (missing file: nobody; at most 2 lines, anything else passed over) */
static void scr_poll(uint64_t now)
{
    if (now < scr_next) return;
    scr_next = now + 1000;
    void *d = 0;
    size_t len = 0;
    int n = 0, used[2] = { 0, 0 };
    char name[2][SCR_NAME];
    if (vfs_read_all(SCR_WATCH, &d, &len, 512) == 0 && d)
        for (char *l = d; *l && n < 2; ) {
            char *e = strchr(l, '\n');
            size_t m = e ? (size_t)(e - l) : strlen(l), k = !strncmp(l, "used ", 5) ? 5 : !strncmp(l, "shown ", 6) ? 6 : 0;
            if (k && m > k && scr_name_ok(l + k, m - k)) {
                used[n] = k == 5;
                memcpy(name[n], l + k, m - k);
                name[n][m - k] = 0;
                n++;
            }
            l = e ? e + 1 : l + m;
        }
    kmfree(d);
    int same = n == scr_w.n;
    for (int i = 0; i < n && same; i++) same = used[i] == scr_w.used[i] && !strcmp(name[i], scr_w.name[i]);
    if (same) return;
    scr_w.n = n;
    for (int i = 0; i < n; i++) { scr_w.used[i] = used[i]; strlcpy(scr_w.name[i], name[i], SCR_NAME); }
    if (scr_tip_l) { wm_layer_free(scr_tip_l); scr_tip_l = 0; }     /* its words changed: made again while still hovered */
    dirty = 1;
}

static void scr_text(char *b, size_t cap)                /* "Shown on A", "Used from A and B", "Used from A, shown on B" */
{
    const char *w0 = scr_w.used[0] ? "Used from" : "Shown on";
    if (scr_w.n < 2) ksnprintf(b, cap, "%s %s", w0, scr_w.name[0]);
    else if (scr_w.used[0] == scr_w.used[1]) ksnprintf(b, cap, "%s %s and %s", w0, scr_w.name[0], scr_w.name[1]);
    else ksnprintf(b, cap, "%s %s, %s %s", w0, scr_w.name[0], scr_w.used[1] ? "used from" : "shown on", scr_w.name[1]);
}

/* Stop sharing: on=0, the other lines kept; the whole file under another name, then renamed (mode 600) */
static void scr_stop(void)
{
    void *d = 0;
    size_t len = 0, k = 0;
    char out[1024], tmp[sizeof SCR_CONF + 8];
    k = (size_t)ksnprintf(out, sizeof out, "on=0\n");
    if (vfs_read_all(SCR_CONF, &d, &len, 4096) == 0 && d)
        for (char *l = d; *l; ) {
            char *e = strchr(l, '\n');
            size_t m = e ? (size_t)(e - l) : strlen(l);
            if (m && strncmp(l, "on=", 3) && k + m + 2 < sizeof out) { memcpy(out + k, l, m); k += m; out[k++] = '\n'; }
            l = e ? e + 1 : l + m;
        }
    kmfree(d);
    ksnprintf(tmp, sizeof tmp, "%s.new", SCR_CONF);
    dv_unlink(tmp);
    int fd = dv_open(tmp, DV_O_WRONLY | DV_O_CREAT | DV_O_TRUNC | DV_O_CLOEXEC, 0600);
    long r = fd < 0 ? fd : dv_write(fd, out, k);
    if (fd >= 0) dv_close(fd);
    if (r == (long)k) r = dv_rename(tmp, SCR_CONF);
    else dv_unlink(tmp);
    klog(r < 0 ? KLOG_WARN : KLOG_INFO, "shell: screens stop sharing%s", r < 0 ? " failed" : "");
    scr_next = 0;                                        /* looked at again at the next tick */
}

static void scr_chosen(void *arg, int command, int index)
{
    (void)arg; (void)index;
    if (command == 1) scr_stop();
}
static void scr_menu(int bx)
{
    /* no computer's name here: a menu logs its words ("ui: menu ...") */
    static const struct ui_menu_item it[5] = {
        { "The other computer no longer sees this screen.", 0, 0, 0, UI_MI_DISABLED, 0, 0 },
        { "To share it again: Settings > Remote.", 0, 0, 0, UI_MI_DISABLED, 0, 0 },
        { 0, 0, 0, 0, 0, 0, 0 },
        { "Stop sharing", 1, 0, 0, 0, 0, 0 },
        { "Keep sharing", 2, 0, 0, 0, 0, 0 },
    };
    sh_menu_popup(bx, sh_work_h, it, 5, "Stop sharing?", scr_chosen, 0, 300);
}

/* the teal monitor: the screen, its foot, and a dot that says it is watched; a pointer in it when it is used too */
static void scr_paint(ui_gc *g, int x, int y, int w, int h)
{
    const ui_color teal = UI_HEX(0x2EC4B6), deep = UI_HEX(0x0E5A55);
    int sw = 24, sh = 16, sx = x + (w - sw) / 2, sy = y + (h - sh) / 2 - 3;
    ui_fill_round(g, sx, sy, sw, sh, 3, TB_TEXT);
    ui_fill_round(g, sx + 2, sy + 2, sw - 4, sh - 4, 2, teal);
    ui_fill(g, sx + sw / 2 - 1, sy + sh, 3, 3, TB_TEXT);              /* the neck */
    ui_fill_round(g, sx + sw / 2 - 6, sy + sh + 3, 13, 2, 1, TB_TEXT); /* the foot */
    int used = scr_w.used[0] || (scr_w.n > 1 && scr_w.used[1]);
    if (used)                                                          /* a small pointer: keys and mouse come in too */
        for (int k = 0; k < 7; k++) ui_fill(g, sx + 7, sy + 4 + k, 1 + k * 2 / 3, 1, deep);
    ui_fill_round(g, sx + sw - 5, sy - 3, 8, 8, 4, TB_TEXT);           /* the dot: watched now */
    ui_fill_round(g, sx + sw - 4, sy - 2, 6, 6, 3, teal);
}

static struct ui_layer *tip_new(int x, int w, int h);
static void scr_tip(int on, int bx)
{
    if (!on) { if (scr_tip_l) { wm_layer_free(scr_tip_l); scr_tip_l = 0; } return; }
    if (scr_tip_l || !scr_w.n) return;
    char b[120];
    scr_text(b, sizeof b);
    const struct font *f = ui_font(UI_FONT_SMALL);
    int w = ui_text_width(f, b, -1) + 24, h = f->line_h + 14, x = bx + w > sh_scr_w - 8 ? sh_scr_w - 8 - w : bx;
    if (!(scr_tip_l = tip_new(x, w, h))) return;
    ui_gc g;
    wm_layer_gc(scr_tip_l, &g);
    ui_text(&g, f, 12, 7, b, -1, TB_TEXT);
    scr_tip_l->visible = 1;
    wm_layer_damage(scr_tip_l);
}

/* ------------------------------------------------------------------ sensors and power plan */
#define SENS_CONF "/etc/devios/sensors.conf"
static char sens_txt[48], sens_detail[640], sens_fan[12], sens_man[8], sens_modes[64], sens_lvls[32], sens_auto[12];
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
        sens_fan[0] = sens_man[0] = sens_modes[0] = sens_lvls[0] = sens_auto[0] = 0;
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
                } else if (!strncmp(l, "@fanauto ", 9)) {   /* who runs the fans on auto: devios (its curve), board */
                    size_t j = 0;
                    for (const char *q = l + 9; *q && *q != '\n' && j < sizeof sens_auto - 1; q++) sens_auto[j++] = *q;
                    sens_auto[j] = 0;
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
        static uint64_t said;                   /* sweep3: the text changes with each degree and rpm, every 2 s: once a minute in the log */
        strlcpy(sens_txt, t, sizeof sens_txt);
        if (!said || now - said >= 60000) {
            said = now;
            ui_mk("taskbar: sensors \"%s\"", sens_txt);
        }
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
                sens_items[n++] = (struct ui_menu_item){ i ? labels[i] : !strcmp(sens_auto, "devios") ? "Fans: Auto (DeviOS)" :
                                                         !strcmp(sens_auto, "board") ? "Fans: Auto (board)" : labels[0],
                                                         1 + i, 0, 0, !strcmp(sens_fan, modes[i]) ? UI_MI_CHECKED : 0, 0, 0 };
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
    ui_fill(&g, 0, 0, w, h, ui_tint(UI_T_BAR_TIP));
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

/* DeviBuilder's button beside Start: there while the app "devibuilder" is installed.  Its window (the resizable one with that title:
 * the keeper's cards are dialogs) has no button of its own then; a click pops it out above the button, brings it to the front, or minimises it. */
static uint64_t db_place;                                    /* a click started it: the window that comes is put above the button */
static uint32_t db_placed;
/* An account with assistant=chat in its desktop.conf (simple.h) has the Help chat there instead, a button with its words: DeviBuilder's own is hidden. */
#define HC_W 150                                             /* the Help chat's button: a bubble and the words */
static int db_chat(void) { return sh_sd.assistant == SDA_CHAT; }
static const char *db_name(void) { return db_chat() ? "Help chat" : "DeviBuilder"; }
static int db_app(void)
{
    const char *id = db_chat() ? "helpchat" : "devibuilder";
    for (int i = 0; i < sh_napps; i++) if (!strcmp(sh_apps[i].id, id) && (sh_app_listed(&sh_apps[i]) || db_chat())) return i;
    return -1;
}
static int db_is(const struct sh_win *w)
{
    return (w->flags & UI_WIN_RESIZABLE) && !(w->flags & UI_WIN_DIALOG) && !(w->state & SH_WIN_HIDDEN) && !strcmp(w->title, db_name());
}
static int db_win(void)
{
    for (int i = 0; i < sh_nwins; i++) if (db_is(&sh_wins[i])) return i;
    return -1;
}
static void db_tip(int on, int bx)
{
    if (!on) { if (db_tip_l) { wm_layer_free(db_tip_l); db_tip_l = 0; } return; }
    if (db_tip_l) return;
    const struct font *f = ui_font(UI_FONT_SMALL);
    int w = ui_text_width(f, db_name(), -1) + 24, h = f->line_h + 14;
    if (!(db_tip_l = tip_new(bx, w, h))) return;
    ui_gc g;
    wm_layer_gc(db_tip_l, &g);
    ui_text(&g, f, 12, 7, db_name(), -1, TB_TEXT);
    db_tip_l->visible = 1;
    wm_layer_damage(db_tip_l);
}
static void db_click(void)
{
    int i = db_win();
    if (i < 0) { db_place = wm_now(); db_placed = 0; sh_launch(db_chat() ? "helpchat" : "devibuilder", 0); return; }     /* it starts, or its keeper shows the window again */
    sh_activate(sh_wins[i].id, 0);                           /* minimised or behind: to the front; in front: minimised */
}
static void db_tick(void)                                    /* the window a click started: above the button, once */
{
    int i = db_win();
    if (!db_place) return;
    if (wm_now() - db_place > 20000) { db_place = 0; return; }
    if (i < 0 || sh_wins[i].id == db_placed || !sh_wins[i].ch) return;
    const struct sh_win *w = &sh_wins[i];
    db_placed = w->id;
    db_place = 0;
    sh_win_move(w->id, 8, KMAX(sh_work_h - (w->top + w->ch) - 8, 0));
}

/* The Help chat's question (the keeper's window "Help chat asks", apps/keeper/kp_card.c): once, in the middle of the chat (else of the screen),
 * where nobody can miss it.  The compositor would cascade it like any new window. */
static uint32_t hc_placed;
static void hc_tick(void)
{
    int c = -1, q = -1;
    for (int i = 0; i < sh_nwins; i++) {
        const struct sh_win *w = &sh_wins[i];
        if (w->state & SH_WIN_HIDDEN) continue;
        if (!strcmp(w->title, "Help chat asks")) q = i;
        else if (!strcmp(w->title, "Help chat") && (w->flags & UI_WIN_RESIZABLE) && !(w->state & SH_WIN_MIN)) c = i;
    }
    if (q < 0 || sh_wins[q].id == hc_placed || !sh_wins[q].ch) return;
    const struct sh_win *a = &sh_wins[q];
    int fh = a->top + a->ch, x, y;
    hc_placed = a->id;
    if (c >= 0) { const struct sh_win *b = &sh_wins[c]; x = b->x + (b->cw - a->cw) / 2; y = b->y + (b->top + b->ch - fh) / 2; }
    else { x = (sh_scr_w - a->cw) / 2; y = (sh_work_h - fh) / 2; }
    x = KCLAMP(x, 0, KMAX(sh_scr_w - a->cw, 0));
    y = KCLAMP(y, 0, KMAX(sh_work_h - fh, 0));
    sh_win_move(a->id, x, y);
    ui_mk("taskbar: the Help chat's question in the middle (%s)", c >= 0 ? "of the chat" : "of the screen");
}

/* the Simple desktop (sh_home.c): Start and Home with their words, the windows as big buttons with their names, the volume
 * (and the brightness where there is a backlight), the clock with the date; nothing technical */
#define SB_START_W 116
#define SB_HOME_W  124
#define SB_WIN_W   250
static void simple_clock(char *b, size_t cap)
{
    static const char *const d3[] = { "Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat" };
    static const char *const m3[] = { "Jan", "Feb", "Mar", "Apr", "May", "Jun", "Jul", "Aug", "Sep", "Oct", "Nov", "Dec" };
    struct clock_tm tm;
    clock_localtime((int64_t)(clock_time_ms() / 1000), &tm);
    if (tm.year < 2000) { strlcpy(b, sh_tray.clock, cap); return; }
    ksnprintf(b, cap, "%s   %s %d %s", sh_tray.clock, d3[tm.wday % 7], tm.mday, m3[(tm.mon + 11) % 12]);
}

static void layout_simple(void)
{
    int W = sh_scr_w;
    nbtn = 0;
    const struct font *fb = ui_font(UI_FONT_BOLD);
    int hca = db_chat() ? db_app() : -1, hcw = hca >= 0 ? db_win() : -1;          /* the Help chat after Home (assistant=chat) */
    tb_piece[0] = (struct ui_rect){ 8, TB_PY, 4 + SB_START_W + TB_PAD + SB_HOME_W + 4 + 4 + (hca >= 0 ? HC_W + TB_PAD : 0), TB_PH };
    btns[nbtn++] = (struct tbtn){ 1, 12, SB_START_W, -1, -1, sm_layer != 0 };
    btns[nbtn++] = (struct tbtn){ 14, 12 + SB_START_W + TB_PAD, SB_HOME_W, -1, -1, 0 };
    if (hca >= 0) btns[nbtn++] = (struct tbtn){ 13, 12 + SB_START_W + TB_PAD + SB_HOME_W + TB_PAD, HC_W, hca, hcw,
                                                hcw >= 0 && (sh_wins[hcw].state & (SH_WIN_FOCUSED | SH_WIN_MIN)) == SH_WIN_FOCUSED };
    char ck[48];
    simple_clock(ck, sizeof ck);
    int cw = ui_text_width(fb, ck, -1) + 28;
    int bri = qs_has_bright() ? 44 : 0, mic = vp_recording() ? 44 : 0, scr = scr_w.n ? 44 : 0;
    int rw = scr + mic + 44 + bri + cw + 8, rx = W - 8 - rw, x = rx + 4;
    tb_piece[2] = (struct ui_rect){ rx, TB_PY, rw, TB_PH };
    if (scr) { btns[nbtn++] = (struct tbtn){ 15, x, 44, -1, -1, 0 }; x += 44; }
    if (mic) { btns[nbtn++] = (struct tbtn){ 12, x, 44, -1, -1, 0 }; x += 44; }
    btns[nbtn++] = (struct tbtn){ 5, x, 44, -1, -1, 0 }; x += 44;
    if (bri) { btns[nbtn++] = (struct tbtn){ 11, x, bri, -1, -1, 0 }; x += bri; }
    btns[nbtn++] = (struct tbtn){ 6, x, cw, -1, -1, 0 };
    int c0 = nbtn, avail = rx - 12 - (8 + tb_piece[0].w + 12), tw = 8;
    for (int i = 0; i < sh_nwins && nbtn < BTN_MAX - 1; i++) {
        const struct sh_win *w = &sh_wins[i];
        if (!on_taskbar(w) || (hca >= 0 && i == hcw)) continue;        /* the Help chat: its button is beside Home */
        int bw = SB_WIN_W;
        if (tw + bw > avail) {                      /* many windows: narrower, but every one has its button */
            int left = 0;
            for (int k = i; k < sh_nwins; k++) left += on_taskbar(&sh_wins[k]);
            bw = (avail - tw) / (left ? left : 1) - TB_PAD;
            if (bw < 120) break;
        }
        btns[nbtn++] = (struct tbtn){ 3, 0, bw, -1, i, (w->state & SH_WIN_FOCUSED) != 0 };
        tw += bw + TB_PAD;
    }
    tb_piece[1].w = 0;
    if (nbtn > c0) {
        tw += 8 - TB_PAD;
        int cx = 8 + tb_piece[0].w + 12;             /* beside Home, where the eye is */
        tb_piece[1] = (struct ui_rect){ cx, TB_PY, tw, TB_PH };
        x = cx + 8;
        for (int i = c0; i < nbtn; i++) { btns[i].x = x; x += btns[i].w + TB_PAD; }
    }
}

static void layout(void)
{
    int W = sh_scr_w;
    if (sh_simple_on) { layout_simple(); return; }
    nbtn = 0;
    int dba = db_app(), dbw = dba >= 0 ? db_win() : -1, dbb = db_chat() ? HC_W : TB_BTN_W;
    int lw = TB_BTN_W + 8 + sh_nwidgets * (TB_BTN_W + TB_PAD) + (dba >= 0 ? dbb + TB_PAD : 0);
    tb_piece[0] = (struct ui_rect){ 8, TB_PY, lw, TB_PH };
    btns[nbtn++] = (struct tbtn){ 1, 12, TB_BTN_W, -1, -1, sm_layer != 0 };
    int wx = 12 + TB_BTN_W + TB_PAD;
    if (dba >= 0) {
        btns[nbtn++] = (struct tbtn){ 13, wx, dbb, dba, dbw, dbw >= 0 && (sh_wins[dbw].state & (SH_WIN_FOCUSED | SH_WIN_MIN)) == SH_WIN_FOCUSED };
        wx += dbb + TB_PAD;
    }
    for (int i = 0; i < sh_nwidgets; i++)
        btns[nbtn++] = (struct tbtn){ 10, wx + i * (TB_BTN_W + TB_PAD), TB_BTN_W, i, -1, 0 };
    int sw = sens_txt[0] ? ui_text_width(ui_font(UI_FONT_BODY), sens_txt, -1) + 20 : 0;
    int pw = pp_plan >= 0 ? 40 : 0;
    int upd = sh_tray.upd_badge;
    int bri = qs_has_bright() ? 40 : 0;             /* no backlight, no button */
    int mic = vp_recording() ? 40 : 0;              /* only while a program records */
    int scr = scr_w.n ? 40 : 0;                     /* Screens: only while another computer watches */
    int rw = scr + (upd ? 40 : 0) + mic + 40 + 40 + bri + pw + sw + 80 + 8, rx = W - 8 - rw, x = rx + 4;
    tb_piece[2] = (struct ui_rect){ rx, TB_PY, rw, TB_PH };
    if (scr) { btns[nbtn++] = (struct tbtn){ 15, x, 40, -1, -1, 0 }; x += 40; }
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
        if (!on_taskbar(w) || (dba >= 0 && i == dbw)) continue;        /* DeviBuilder's: its button is beside Start */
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
    case 13: return db_name();
    case 14: return "Home";
    case 15: return "Screens";                          /* never the computer's name: this is logged */
    case 8: return "Sensors";
    case 9: return "Power plan";
    case 10: return sh_widgets[b->app].label[0] ? sh_widgets[b->app].label : "Widget";
    default: return "Clock";
    }
}

/* sweep3: when only the buttons' places changed (a window's new title made its button wider or narrower, and the
 * others moved), only the buttons whose line changed are logged: every such title logged all of them (97,000 lines in a
 * night on the test PC).  When the buttons themselves change (one comes or goes) all of them are logged as before:
 * The last marker of a name is the one that counts */
static char said[BTN_MAX][160], said_new[BTN_MAX][160];
static int nsaid;

static void report(int log, int full)
{
    struct sh_btnrec r[BTN_MAX];
    int n = 0;
    for (int i = 0; i < nbtn; i++) {
        const struct tbtn *b = &btns[i];
        if (log) {
            char *m = said_new[i];
            ksnprintf(m, sizeof said_new[i], "taskbar: button \"%s\" %d,%d,%d,%d", btn_name(b), b->x, sh_work_h + TB_BY, b->w, TB_BH);
            int j = 0;
            while (!full && j < nsaid && strcmp(said[j], m)) j++;
            if (full || j == nsaid) ui_mk("%s", m);
        }
        if (b->kind > 3 && b->kind != 13) continue;
        uint32_t kind = b->kind == 13 ? (b->win >= 0 ? 3 : 2) : (uint32_t)b->kind;            /* DeviBuilder's window minimises into its button */
        uint32_t key = kind == 3 ? sh_wins[b->win].id : b->kind == 13 ? (uint32_t)b->app : 0;
        r[n++] = (struct sh_btnrec){ kind, key, b->x, sh_work_h + TB_BY, b->w, TB_BH };
    }
    if (log) {                                                  /* sweep3: what is said now: the buttons there are */
        memcpy(said, said_new, sizeof said[0] * (size_t)nbtn);
        nsaid = nbtn;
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

/* machine-color: the arrival (sh_arrive.c): ms into it, -1 none.  The bar slides up from the bottom edge and fades in
 * (0..460 ms), the tray and the clock fade in after it (300..650 ms) */
static int tb_am = -1;
static void arrive_fade(void)
{
    int ka = tb_am >= 300 ? 256 : tb_am * 256 / 300, kt = tb_am < 300 ? 0 : tb_am >= 650 ? 256 : (tb_am - 300) * 256 / 350;
    int tx0 = gfx_px(tb_piece[2].x), tx1 = gfx_px(tb_piece[2].x + tb_piece[2].w);
    for (int y = 0; y < tb_layer->ph; y++) {
        uint32_t *row = tb_layer->px + (size_t)y * (size_t)tb_layer->pw;
        for (int x = 0; x < tb_layer->pw; x++) {
            uint32_t a = row[x] >> 24;
            if (!a) continue;
            int k = tb_piece[2].w && x >= tx0 && x < tx1 ? ka * kt >> 8 : ka;
            row[x] = (row[x] & 0xFFFFFFu) | (a * (uint32_t)k >> 8) << 24;
        }
    }
}

static void paint(void)
{
    if (!tb_layer) return;
    ui_gc g;
    wm_layer_gc(tb_layer, &g);
    int W = tb_layer->w, H = sh_tb_h;
    gfx_clear(&g, 0, 0, W, H, 0);
    for (int i = 0; i < 3; i++) {
        struct ui_rect *p = &tb_piece[i];
        if (!p->w) continue;
        ui_fill_round(&g, p->x, p->y, p->w, p->h, 14, UI_TINT_A(UI_T_BAR, 224));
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
            if (sh_simple_on) {                     /* the Simple desktop: the logo and the word */
                const struct font *fb = ui_font(UI_FONT_BOLD);
                ui_icon(&g, ICON_X_LOGO, 28, x + 10, y + (h - 28) / 2);
                ui_text(&g, fb, x + 46, y + (h - fb->line_h) / 2, "Start", -1, TB_TEXT);
                break;
            }
            ui_icon(&g, ICON_X_LOGO, 32, x + (w - 32) / 2, y + (h - 32) / 2);
            break;
        case 14: {                                  /* the Simple desktop's Home: a house and the word */
            const struct font *fb = ui_font(UI_FONT_BOLD);
            ui_fill_round(&g, x, y, w, h, 10, gfx_alpha(ui_cur_theme.accent, hv ? 200 : 140));
            int hx = x + 12, hy = y + (h - 24) / 2;
            for (int k = 0; k < 11; k++) ui_fill(&g, hx + 11 - k, hy + k, 2 + 2 * k, 1, TB_TEXT);   /* the roof */
            ui_fill(&g, hx + 3, hy + 11, 18, 12, TB_TEXT);
            ui_fill(&g, hx + 10, hy + 15, 5, 8, gfx_alpha(ui_cur_theme.accent, 255) | 0xFF000000u);  /* the door */
            ui_text(&g, fb, x + 46, y + (h - fb->line_h) / 2, "Home", -1, TB_TEXT);
            break;
        }
        case 3: {
            if (b->win < 0 || b->win >= sh_nwins) break;     /* laid out for an older list: never another window's title */
            const struct sh_win *win = &sh_wins[b->win];
            if (win->state & SH_WIN_GHOST) sh_spinner(&g, x + 22, y + h / 2, 9, TB_TEXT);
            else sh_win_icon(&g, win, 24, x + 10, y + (h - 24) / 2);
            struct ui_rect tr = { x + 42, y, w - 52, h };
            ui_text_box(&g, sh_simple_on ? ui_font(UI_FONT_BOLD) : f, tr, win->title, (win->state & SH_WIN_MIN) ? lilac(170) : TB_TEXT,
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
        case 15: scr_paint(&g, x, y, w, h); break;
        case 10: {                          /* an addon widget: a chat bubble */
            int bx = x + 12, bw = w - 24, by = y + (h - 20) / 2, bh = 18;
            ui_fill_round(&g, bx, by, bw, bh, 6, TB_TEXT);
            ui_fill_round(&g, bx + 5, by + bh - 3, 8, 6, 2, TB_TEXT);
            break;
        }
        case 9: pp_paint(&g, x, y, w, h); break;
        case 13:
            if (db_chat()) {                        /* the Help chat: a speech bubble and its words */
                const struct font *fb = ui_font(UI_FONT_BOLD);
                int bx = x + 10, by = y + (h - 22) / 2;
                ui_fill_round(&g, x, y, w, h, 10, gfx_alpha(ui_cur_theme.accent, hv ? 200 : 140));
                ui_fill_round(&g, bx, by, 26, 17, 6, TB_TEXT);
                for (int k = 0; k < 6; k++) ui_fill(&g, bx + 6, by + 16 + k, 6 - k, 1, TB_TEXT);
                ui_text(&g, fb, x + 44, y + (h - fb->line_h) / 2, "Help chat", -1, TB_TEXT);
            } else sh_app_icon(&g, &sh_apps[b->app], 32, x + (w - 32) / 2, y + (h - 32) / 2);
            if (b->win >= 0) { int uw = b->active ? 24 : 10; ui_fill_round(&g, x + (w - uw) / 2, H - 6, uw, 3, 1, b->active ? ui_cur_theme.accent : UI_ARGB(160, 255, 255, 255)); }
            break;
        case 8: {
            int tw = ui_text_width(f, sens_txt, -1);
            ui_text(&g, f, x + (w - tw) / 2, y + (h - f->line_h) / 2, sens_txt, -1, lilac(210));
            break;
        }
        case 6: {
            if (sh_simple_on) {                     /* with the date */
                char ck[48];
                const struct font *fb = ui_font(UI_FONT_BOLD);
                simple_clock(ck, sizeof ck);
                int tw = ui_text_width(fb, ck, -1);
                ui_text(&g, fb, x + (w - tw) / 2, y + (h - fb->line_h) / 2, ck, -1, TB_TEXT);
                break;
            }
            int tw = ui_text_width(f, sh_tray.clock, -1);
            ui_text(&g, f, x + (w - tw) / 2, y + (h - f->line_h) / 2, sh_tray.clock, -1, TB_TEXT);
            break;
        }
        }
    }
    if (tb_am >= 0) arrive_fade();
    wm_layer_damage(tb_layer);
}

void tb_arrive(int ms)
{
    if (!tb_layer) return;
    int off = 0;
    tb_am = ms;
    if (ms >= 0) {                                   /* ease-out from below the screen's edge */
        int u = 1024 - (ms >= 460 ? 1024 : ms * 1024 / 460);
        off = (int)((int64_t)(sh_tb_h + 8) * u / 1024 * u / 1024 * u / 1024);
    }
    if (!tb_layer->visible) tb_layer->visible = 1;
    wm_layer_move(tb_layer, 0, sh_work_h + off);
    if (dirty) tb_tick();                            /* a new window list: the buttons laid out for it first (they index sh_wins) */
    else paint();
}

void tb_repaint(void) { dirty = 1; tb_tick(); }

void tb_tick(void)
{
    if (!tb_layer) return;
    uint64_t now = wm_now();
    sens_poll(now);
    pp_poll(now);
    scr_poll(now);
    db_tick();
    hc_tick();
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
    int changed = on != nbtn, moved = 0;
    for (int i = 0; i < nbtn && !changed; i++) {
        changed = old[i].kind != btns[i].kind || old[i].win != btns[i].win || old[i].app != btns[i].app
                  || ((btns[i].kind == 3 || btns[i].kind == 13) && old[i].win >= 0 && btns[i].win >= 0 && sh_wins[old[i].win].id != sh_wins[btns[i].win].id);
        moved |= old[i].x != btns[i].x;
    }
    if (changed || moved) report(1, changed);           /* sweep3: only moved: the lines that changed */
    paint();
}

void tb_init(void)
{
    tb_layer = wm_layer_new(LK_TASKBAR, 0, sh_work_h, sh_scr_w, sh_tb_h, 1);
    if (!tb_layer) { klog(KLOG_ERR, "dv-shell: no taskbar layer"); return; }
    tb_layer->visible = !arrive_waiting();           /* machine-color: it slides up when the desktop arrives */
    sens_poll(wm_now());
    pp_poll(wm_now());
    strlcpy(clock_was, sh_tray.clock, sizeof clock_was);
    ui_mk("taskbar: clock \"%s\"", clock_was);
    layout();
    report(1, 1);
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
    if (b->kind != 6) nh_close();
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
    case 6: tip(0); nh_toggle(); break;                 /* the list of past notifications (sh_note.c) */
    case 9: pp_menu(b->x); break;
    case 8: if (sens_fan[0] || sens_kbd >= 0) sens_menu(b->x); else sens_tip(!sens_tip_l, b->x); break;
    case 7: sh_request(SHQ_UPDATES, 0, 0); break;
    case 10: sh_request(SHQ_WIDGET, sh_widgets[b->app].app, 48); break;
    case 13: db_click(); break;
    case 14: sm_close(); home_show(); break;
    case 15: scr_tip(0, 0); scr_menu(b->x); break;
    }
}

static void set_hot(int h)
{
    if (h == hot) return;
    hot = h;
    dirty = 1;
    tip(h >= 0 && btns[h].kind == 6 && !nh_is_open());
    sens_tip(h >= 0 && btns[h].kind == 8, h >= 0 ? btns[h].x : 0);
    mic_tip(h >= 0 && btns[h].kind == 12, h >= 0 ? btns[h].x : 0);
    db_tip(h >= 0 && btns[h].kind == 13, h >= 0 ? btns[h].x : 0);
    scr_tip(h >= 0 && btns[h].kind == 15, h >= 0 ? btns[h].x : 0);
}

void tb_leave(void) { pressed = -1; set_hot(-1); }

/* a right click on the taskbar: the Task Manager (docs/task-manager.md) */
static void tasks_chosen(void *arg, int command, int index)
{
    (void)arg; (void)index;
    if (command == 1) sh_launch("tasks", 0);
}
static void tasks_menu(int x)
{
    static const struct ui_menu_item it[1] = { { "Task Manager", 1, 0, 0, 0, 0, 0 } };
    qs_close();
    sm_close();
    sh_menu_popup(x, sh_work_h, it, 1, "Taskbar", tasks_chosen, 0, 180);
}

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
    if ((ev->mouse.changed & ev->mouse.buttons & INPUT_BTN_RIGHT) && y >= sh_work_h && !sh_simple_on) tasks_menu(x);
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
/* kind 1 app, 2 restart, 3 shut down, 4 more restarts, 5 into Recovery, 6 cancel; the accounts
 * (docs/accounts.md): 7 lock, 8 switch account, 9 sign out, 10 the account's name (its row), 11 restart anyway, 12 shut down anyway */
struct sitem { int kind; int app; struct ui_rect r; };
static int sm_more;                                       /* 1 "Restart into Recovery", 2 the account's row, 3 another account is signed in: ask */
static int sm_ask_n, sm_ask_kind;                         /* 3: how many other accounts are signed in; 2 restart, 3 shut down */
static char sm_ask_who[ACCT_NAME];
static const char *sm_kname(int k)
{
    static const char *const nm[] = { 0, 0, "Restart", "Shut down", "More ways to restart", "Restart into Recovery", "Cancel", "Lock",
                                      "Switch account", "Sign out", "Account", "Restart anyway", "Shut down anyway" };
    return k >= 2 && k <= 12 ? nm[k] : "Cancel";
}
/* the account's round picture for the footer, made again only when it changed (its photo's time and size) */
#define SM_PIC 64
static uint32_t sm_pic_px[SM_PIC * SM_PIC];
static struct image sm_pic_im;
static char sm_pic_key[160];
static const struct image *sm_pic(const struct acct *a)
{
    char pb[128], key[160];
    struct vfs_stat st;
    const char *p = acct_picture(a, "letter", pb, sizeof pb);
    long long mt = 0, sz = 0;
    if (p[0] == '/' && !vfs_stat(p, &st)) { mt = st.mtime; sz = (long long)st.size; }
    ksnprintf(key, sizeof key, "%s %s %lld %lld", p, a->name, mt, sz);
    if (sm_pic_im.px && !strcmp(key, sm_pic_key)) return &sm_pic_im;
    login_pic_render(sm_pic_px, SM_PIC, p, a->name);
    strlcpy(sm_pic_key, key, sizeof sm_pic_key);
    sm_pic_im = (struct image){ .w = SM_PIC, .h = SM_PIC, .stride = SM_PIC, .px = sm_pic_px, .has_alpha = 1 };
    return &sm_pic_im;
}

/* the account on the screen, and how many others are signed in (/run/devios/sessions, dv-compositor's) */
static int sm_account(struct acct *a, char *other, size_t cap)
{
    void *d = 0;
    size_t n = 0;
    int others = 0, have = !acct_current(a);
    if (other) other[0] = 0;
    if (!vfs_read_all(ACCT_RUNDIR "/sessions", &d, &n, 4096) && d) {
        struct acct all[ACCT_MAX];
        int na = acct_load(all, ACCT_MAX);
        for (char *p = d; *p; ) {
            char *e;
            long u = kstrtol(p, &e, 10);
            if (e == p) break;
            if (!have || u != a->uid) {
                int i = acct_find_uid(all, na, (int)u);
                if (i >= 0 && other && !other[0]) strlcpy(other, all[i].name, cap);
                others++;
            }
            p = e;
            while (*p == '\n' || *p == ' ') p++;
        }
        kmfree(d);
    }
    return have ? others : -1 - others;
}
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
static int sm_scrolls(int kind) { return kind == 1 || kind == 13 || kind == 14 || kind == 15; }   /* in the list that scrolls */
static int sm_in_view(const struct sitem *it, int ly)
{
    return !sm_scrolls(it->kind) || (ly >= SM_TOP && ly < SM_TOP + sm_view_h());
}
static int sm_progs;                    /* the Simple desktop: "More programs" was pressed (the whole list) */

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

/* The Start menu flickered.  dv-compositor composes the menu straight from the pages drawn here
 * (comp_shell.c), on its worker CPU too, whenever a damaged rectangle meets it (a window under it, or the menu's own
 * last repaint: a wheel tick paints twice), and a repaint cleared the whole menu first and drew the apps last, after
 * the account's files were read: a frame composed in between could show it empty.  The menu is drawn into sm_back and
 * copied into its layer in one go; no memory for it: in place, as before. */
static uint32_t *sm_back;
static size_t sm_back_n;

static void sm_paint(void)
{
    ui_gc g;
    wm_layer_gc(sm_layer, &g);
    size_t npx = (size_t)sm_layer->pw * (size_t)sm_layer->ph;
    if (npx != sm_back_n) {
        kmfree(sm_back);
        sm_back = kmalloc(npx * 4);
        sm_back_n = sm_back ? npx : 0;
        if (sm_back) memcpy(sm_back, sm_layer->px, npx * 4);
    }
    if (sm_back) g.px = sm_back;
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
        ui_text(&g, f, 60, ty, sh_simple_on ? "Type to find a program" : "Type to search apps", -1, dim);
        ui_fill(&g, 60, ty + 1, 2, f->line_h - 2, ui_cur_theme.accent);
    }
    nitems = 0;
    int n = sh_napps;
    gfx_gc_clip_l(&g, 0, SM_TOP, W, sm_view_h());
    if (!qlen && sh_simple_on && !sm_progs) {           /* the Simple desktop: the account's tiles first, the rest behind one button */
        int cw = (W - 40 - 12) / 2, y = 80 - sm_off;
        for (int i = 0; i < sh_sd.ntiles; i++) add_item(13, i, 20 + (i % 2) * (cw + 12), y + (i / 2) * 84, cw, 76);
        y += (sh_sd.ntiles + 1) / 2 * 84 + 4;
        add_item(14, -1, 20, y, W - 40, 52);
        end = y + 52;
    } else if (!qlen) {
        int y0 = 76;
        if (sh_simple_on) { add_item(15, -1, 20, 78 - sm_off, W - 40, 48); y0 = 140; }
        ui_text(&g, fb, 24, y0 - sm_off, "Pinned", -1, text);
        int k = 0;
        for (int pass = 0; pass < 2 && k < 12; pass++) {
            for (int i = 0; i < n && k < 12; i++) {
                const struct sh_app *a = &sh_apps[i];
                int mp = (a->flags & SH_APP_MANIFEST) && !(a->flags & SH_APP_BUILTIN) && (a->flags & SH_APP_SPINNED);
                if (mp != (pass == 0)) continue;
                if (!sh_app_listed(a) && !mp) continue;
                if (sh_simple_hides(a)) continue;
                add_item(1, i, 20 + (k % 4) * 120, y0 + 26 - sm_off + (k / 4) * 100, 120, 96);
                k++;
            }
        }
        int y = y0 + 36 - sm_off + (k + 3) / 4 * 100;
        ui_text(&g, fb, 24, y, "All apps", -1, text);
        y += 28;
        static const char *const cats[] = { "System", "Accessories", "Internet", "Development", "Settings" };
        for (int c = 0; c <= 5; c++) {
            int head = 0;
            for (int i = 0; i < n; i++) {
                const struct sh_app *a = &sh_apps[i];
                if (!sh_app_listed(a) || sh_simple_hides(a)) continue;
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
            if (!sh_app_listed(a) || !app_matches(a) || sh_assistant_hides(a)) continue;
            add_item(1, i, 20, y, W - 40, 44);
            y += 48;
            any = 1;
        }
        if (!any) ui_text(&g, f, 28, 92, sh_simple_on ? "Nothing found" : "No apps match", -1, dim);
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
    struct acct me_a;
    int signed_in = sm_account(&me_a, 0, 0) >= 0, many = acct_has_file();
    if (signed_in && many) ui_image_scaled(&g, 18, H - 48, 32, 32, sm_pic(&me_a));    /* its picture, a photo round */
    else ui_icon(&g, ICON_X_LOGO, 24, 22, H - 44);
    if (signed_in && many && sm_more != 2 && sm_more != 3 && sm_more != 4) {   /* the account's name: its row (Lock, Switch account, Sign out) */
        add_item(10, -1, 14, H - 52, 54 + ui_text_width(fb, me_a.name, -1) + 16 - 14, 40);
        ui_text(&g, fb, 54, H - 32 - fb->line_h / 2, me_a.name, -1, text);
    } else if (sm_more != 2 && sm_more != 3 && sm_more != 4) ui_text(&g, fb, 54, H - 32 - fb->line_h / 2, "DeviOS", -1, text);
    if (sm_more == 2) {
        int bw = 122;
        add_item(7, -1, W - 20 - 3 * bw - 2 * 8 - 90 - 8, H - 50, bw - 30, 36);
        add_item(8, -1, W - 20 - 2 * bw - 8 - 90 - 8 - 30, H - 50, bw + 30, 36);
        add_item(9, -1, W - 20 - bw - 90 - 8, H - 50, bw, 36);
        add_item(6, -1, W - 20 - 90, H - 50, 90, 36);
    } else if (sm_more == 4) {                                  /* the Simple desktop: Sign out asks first */
        struct ui_rect tr = { 20, H - 96, W - 40, fb->line_h + 4 };
        ui_text_box(&g, f, tr, "Sign out? Your open programs will close.", text, UI_ALIGN_LEFT | UI_TEXT_ELLIPSIS);
        add_item(16, -1, W - 20 - 150 - 8 - 110, H - 50, 150, 36);
        add_item(6, -1, W - 20 - 110, H - 50, 110, 36);
    } else if (sm_more == 3) {
        char b[96];
        if (sm_ask_n == 1) ksnprintf(b, sizeof b, "%s is still signed in; their unsaved work may be lost.", sm_ask_who);
        else ksnprintf(b, sizeof b, "%d accounts are still signed in; their unsaved work may be lost.", sm_ask_n);
        struct ui_rect tr = { 20, H - 96, W - 40, fb->line_h + 4 };
        ui_text_box(&g, f, tr, b, text, UI_ALIGN_LEFT | UI_TEXT_ELLIPSIS);
        add_item(sm_ask_kind == 3 ? 12 : 11, -1, W - 20 - 180 - 8 - 90, H - 50, 180, 36);
        add_item(6, -1, W - 20 - 90, H - 50, 90, 36);
    } else if (sm_more) {
        add_item(5, -1, W - 20 - 212 - 8 - 90, H - 50, 212, 36);
        add_item(6, -1, W - 20 - 90, H - 50, 90, 36);
    } else {
        struct vfs_stat st;
        if (!sh_simple_on && !vfs_stat("/usr/bin/dv-recovery", &st)) add_item(4, -1, W - 20 - 2 * 116 - 8 - 34, H - 50, 30, 36);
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
        if (it->kind == 13 || it->kind == 14 || it->kind == 15) {    /* the Simple desktop's tiles, More programs, Back */
            if (r.y + r.h <= SM_TOP || r.y >= SM_TOP + sm_view_h()) continue;
            gfx_gc_clip_l(&g, 0, SM_TOP, W, sm_view_h());
            ui_fill_round(&g, r.x, r.y, r.w, r.h, 14, hl ? gfx_alpha(ui_cur_theme.accent, 110) : ui_color_of(UI_C_RAISED));
            if (it->kind == 13) {
                const struct font *fh = ui_font(UI_FONT_HEADING);
                ui_frame_round(&g, r.x, r.y, r.w, r.h, 14, 1, ui_color_of(UI_C_BORDER));
                home_tile_icon(&g, it->app, 48, r.x + 12, r.y + (r.h - 48) / 2);
                struct ui_rect tr = { r.x + 70, r.y, r.w - 78, r.h };
                ui_text_box(&g, fh, tr, sh_sd.t[it->app].label, text, UI_VALIGN_MIDDLE | UI_TEXT_ELLIPSIS);
            } else {
                const char *t = it->kind == 14 ? "More programs" : "Back to my things";
                ui_frame_round(&g, r.x, r.y, r.w, r.h, 14, 2, ui_cur_theme.accent);
                struct ui_rect tr = r;
                ui_text_box(&g, fb, tr, t, text, UI_ALIGN_CENTER | UI_VALIGN_MIDDLE);
            }
            g.clip = whole;
            continue;
        }
        if (it->kind == 1) {
            const struct sh_app *a = &sh_apps[it->app];
            if (r.y + r.h <= SM_TOP || r.y >= SM_TOP + sm_view_h()) { app_k++; continue; }
            gfx_gc_clip_l(&g, 0, SM_TOP, W, sm_view_h());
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
            if ((it->kind >= 7 && it->kind <= 9) || it->kind == 16) {   /* the account's row; Sign out, asked */
                const char *t = sm_kname(it->kind == 16 ? 9 : it->kind);
                ui_text(&g, f, r.x + (r.w - ui_text_width(f, t, -1)) / 2, r.y + (r.h - f->line_h) / 2, t, -1, text);
                continue;
            }
            if (it->kind == 10) continue;                     /* the name, drawn above */
            gfx_icon_tint(&g, it->kind != 3 ? ICON_X_RESTART : ICON_X_POWER, 16, r.x + 12, r.y + 10, it->kind == 3 ? UI_HEX(0xF0506E) : text);
            ui_text(&g, f, r.x + 36, r.y + (r.h - f->line_h) / 2, sm_kname(it->kind), -1, text);
        }
    }
    if (g.px != sm_layer->px) memcpy(sm_layer->px, g.px, npx * 4);     /* the whole menu at once */
    wm_layer_damage(sm_layer);
}

static void sm_log(void)
{
    for (int i = 0; i < nitems; i++) {
        struct sitem *it = &items[i];
        if (!sm_in_view(it, it->r.y + it->r.h / 2)) continue;       /* scrolled out of sight */
        const char *name = it->kind == 1 ? sh_apps[it->app].name : it->kind == 13 ? "tile" : it->kind == 14 ? "More programs" :
                           it->kind == 15 ? "Back to my things" : sm_kname(it->kind == 16 ? 9 : it->kind);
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
    sm_off = sm_press = sm_panned = sm_more = sm_progs = 0;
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
    if (it->kind == 13) { int k = it->app; sm_close(); home_tile_open(k); return; }       /* the Simple desktop */
    if (it->kind == 14 || it->kind == 15) {
        sm_progs = it->kind == 14;
        ui_mk("start: %s", sm_progs ? "more programs" : "back to the tiles");
        sm_off = 0; sm_hot = -1; sm_paint(); sm_log();
        return;
    }
    if (it->kind == 9 && sh_simple_on) { sm_more = 4; sm_hot = -1; ui_mk("start: sign out asks first"); sm_paint(); sm_log(); return; }
    if (it->kind == 16) it->kind = 9;
    if (it->kind == 4 || it->kind == 6) { sm_more = it->kind == 4; sm_hot = -1; sm_paint(); sm_log(); return; }
    if (it->kind == 10) { sm_more = 2; sm_hot = -1; sm_paint(); sm_log(); return; }
    if (it->kind >= 7 && it->kind <= 9) {                  /* dv-compositor does it (user/comp/lock.c) */
        static const char *const ask[] = { "lock", "switch", "signout" };
        sm_close();
        int e = la_ask(ask[it->kind - 7]);
        ui_mk("start: %s (%d)", ask[it->kind - 7], e);
        return;
    }
    if (it->kind == 2 || it->kind == 3) {                  /* another account is signed in: ask first (no name in the log) */
        struct acct a;
        int o = sm_account(&a, sm_ask_who, sizeof sm_ask_who);
        if (o < 0) o = -1 - o;
        if (o > 0) {
            sm_ask_n = o;
            sm_ask_kind = it->kind;
            sm_more = 3;
            sm_hot = -1;
            ui_mk("start: power asks first: %d other account%s signed in", o, o == 1 ? "" : "s");
            sm_paint();
            sm_log();
            return;
        }
    }
    if (it->kind == 11 || it->kind == 12) it->kind = it->kind == 11 ? 2 : 3;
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

/* scaling: the scale changed (dv_shell.c, after the Start menu was closed): the tips go, the taskbar and the kept Start
 * menu are made again at their new real sizes */
void tb_rescale(void)
{
    struct ui_layer **tips[5] = { &date_tip, &sens_tip_l, &mic_tip_l, &db_tip_l, &scr_tip_l };
    for (int i = 0; i < 5; i++) if (*tips[i]) { wm_layer_free(*tips[i]); *tips[i] = 0; }
    if (sm_kept) { wm_layer_free(sm_kept); sm_kept = 0; }
    sm_hide_at = 0;
    hot = pressed = -1;
    if (tb_layer) { wm_layer_free(tb_layer); tb_layer = 0; }
    tb_init();
    sm_prepare();
}
