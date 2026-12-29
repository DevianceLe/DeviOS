/* sh_home.c -- the Simple desktop (docs/accounts.md "Simple desktop"; user/login/simple.h): Home on the desktop layer
 * (a large clock with the day and the date, Text size, big labelled tiles that open with one click), the Help pages,
 * and which account on the screen has it.  Off (simple=0 or no desktop.conf) the desktop is the one it always was.
 * Markers: "home: on (account N, T tiles)", "home: off", "home: tile N", "home: help N", "home: text size P".
 * Never logged: a tile's name or web address. */
#include "sh.h"
#include "vfs.h"
#include "../login/accounts.h"
#include "../login/simple.h"

int sh_simple_on;
struct sd_conf sh_sd;
static char sd_home[ACCT_HOME];
static int acct_no;                               /* the account's place in the file, from 1, for the log */

/* ------------------------------------------------------------------ which account, and does it want it */
static int account_no(void)
{
    struct acct me, all[ACCT_MAX];
    if (acct_current(&me)) return 1;
    int n = acct_load(all, ACCT_MAX), i = acct_find_uid(all, n, me.uid);
    return i >= 0 ? i + 1 : 1;
}

static void home_changed(int was)
{
    ui_menu_close_all();
    sm_close();
    qs_close();
    tb_dirty();
    tb_repaint();
    desk_repaint();
    wm_frames_theme();
    if (sh_simple_on) ui_mk("home: on (account %d, %d tiles)", acct_no, sh_sd.ntiles);
    else if (was) ui_mk("home: off");
    if (!sh_simple_on && sh_sd.nicons) ui_mk("desktop: %d icons of account %d", sh_sd.nicons, acct_no);
}

void simple_check(int force)
{
    static uint64_t at;
    static struct { int64_t m; uint64_t ino, size; } seen[2];
    uint64_t now = wm_now();
    if (!force && now < at) return;
    at = now + 1000;
    char conf[160];
    struct vfs_stat st[2];
    memset(st, 0, sizeof st);
    vfs_stat(ACCT_RUN, &st[0]);
    ksnprintf(conf, sizeof conf, "%s/.config/devios/" SD_NAME, sd_home[0] ? sd_home : ACCT_OLD_HOME);
    vfs_stat(conf, &st[1]);
    int changed = force;
    for (int i = 0; i < 2; i++)
        if (seen[i].m != st[i].mtime || seen[i].ino != st[i].ino || seen[i].size != st[i].size) {
            changed = 1;
            seen[i].m = st[i].mtime; seen[i].ino = st[i].ino; seen[i].size = st[i].size;
        }
    if (!changed) return;
    char home[ACCT_HOME];
    struct sd_conf c;
    sd_load_current(&c, home, sizeof home);
    int was = sh_simple_on, homechg = strcmp(home, sd_home) != 0;
    int same = !homechg && c.simple == sh_sd.simple && !memcmp(&c, &sh_sd, sizeof c);
    strlcpy(sd_home, home, sizeof sd_home);
    if (homechg) {                                 /* another account: its own file, looked at next time too */
        ksnprintf(conf, sizeof conf, "%s/.config/devios/" SD_NAME, sd_home);
        memset(&st[1], 0, sizeof st[1]);
        vfs_stat(conf, &st[1]);
        seen[1].m = st[1].mtime; seen[1].ino = st[1].ino; seen[1].size = st[1].size;
    }
    sh_sd = c;
    sh_simple_on = c.simple;
    acct_no = account_no();
    if (!same || force) home_changed(was);
}

/* who helps the account (desktop.conf assistant=, simple.h): with the Help chat DeviBuilder is in none of its lists, also not in the search.  The
 * Help chat itself is listed for every account (not account specific) */
int sh_assistant_hides(const struct sh_app *a)
{
    if (!a) return 0;
    return sh_sd.assistant == SDA_CHAT && (!strcmp(a->id, "devibuilder") || !strcmp(a->id, "devibuilder-original") || !strcmp(a->id, "my-devibuilder"));
}

/* the program that is not shown in the Simple desktop's lists (it still exists: the search finds it) */
int sh_simple_hides(const struct sh_app *a)
{
    if (sh_assistant_hides(a)) return 1;
    static const char *const ids[] = { "terminal", "devibuilder", "devibuilder-original", "my-devibuilder", "tasks", "dvcomp",
                                       "dvshell", "dvsound", "update", "gltest", "gallery", "virtual-machines", "dvmixer", 0 };
    if (!sh_simple_on || !a) return 0;
    if (!strcmp(a->id, "files")) return 0;                        /* pictures and letters */
    for (int i = 0; ids[i]; i++) if (!strcmp(a->id, ids[i])) return 1;
    return !strcmp(a->cat, "System") || !strcmp(a->cat, "Development");
}

/* ------------------------------------------------------------------ opening a tile */
static int app_index(const char *id)
{
    for (int i = 0; i < sh_napps; i++) if (!strcmp(sh_apps[i].id, id)) return i;
    return -1;
}

/* an app of a tile or icon; "chrome" is any app with chrome in its id, as for browser= */
int sh_sd_app(const char *id)
{
    int i = app_index(id);
    for (int k = 0; i < 0 && !strcmp(id, "chrome") && k < sh_napps; k++) if (sh_app_is_chrome(&sh_apps[k])) i = k;
    return i;
}

/* the browser for web pages (tiles, icons, the desktop's browser icon): the account's list (browser=; Settings > Programs > Default
 * browser), then Chrome, Firefox and DeviOS's own Browser (only the web edition has it); "chrome" is any app with chrome in its id
 * (Google Chrome's package names it as it likes; sd_browser).  Not one whose package went (its manifest is gone).  -1: none is installed */
static int browser_there(const char *id, char *out, size_t cap)
{
    int i = app_index(id);
    if (i < 0 && !strcmp(id, "chrome"))
        for (int k = 0; k < sh_napps && i < 0; k++) if (strstr(sh_apps[k].id, "chrome") && (sh_apps[k].flags & SH_APP_MANIFEST) && sh_app_listed(&sh_apps[k])) i = k;
    if (i < 0 || !sh_app_listed(&sh_apps[i])) return 0;
    strlcpy(out, sh_apps[i].id, cap);
    return 1;
}
int sh_browser_app(void)
{
    char id[48];
    return sd_browser(&sh_sd, browser_there, id, sizeof id) ? app_index(id) : -1;
}

void home_help(int page);
void home_tile_open(int k)
{
    if (k < 0 || k >= sh_sd.ntiles) return;
    ui_mk("home: tile %d (%s)", k + 1, sd_kind_word(sh_sd.t[k].kind));
    sh_sd_open(&sh_sd.t[k]);
}

void sh_sd_open(const struct sd_tile *t)
{
    if (t->kind == SDT_HELP) { home_help(0); return; }
    if (t->kind == SDT_WEB) {
        int b = sh_browser_app();
        if (b < 0) { ui_notify("No web browser", SH_NO_BROWSER, UI_ICON_WARNING); return; }
        sh_launch(sh_apps[b].id, t->target);
        return;
    }
    int i = sh_sd_app(t->target);
    if (i < 0) { ui_notify("Not on this computer", "This program is not installed.", UI_ICON_WARNING); return; }
    char arg[160];
    if (t->arg[0] == '~') ksnprintf(arg, sizeof arg, "%s%s", sd_home, t->arg + 1);
    else strlcpy(arg, t->arg, sizeof arg);
    sh_launch(sh_apps[i].id, arg[0] ? arg : 0);
}

/* a tile's picture: the app's own, a letter in a circle for a web page, a question mark for Help */
void home_tile_icon(ui_gc *g, int k, int size, int x, int y)
{
    const struct sd_tile *t = &sh_sd.t[k];
    int i = t->kind == SDT_APP ? sh_sd_app(t->target) : -1;
    if (i >= 0) { sh_app_icon(g, &sh_apps[i], size, x, y); return; }
    if (t->kind == SDT_WEB && t->arg[0]) { sh_style_icon(g, sh_web_picture(t->arg, t->target), size, x, y); return; }   /* its picture word */
    static const uint32_t hues[] = { 0x3C8DE0, 0xE0457B, 0x3CB878, 0xE0A030, 0x8F5BD6, 0x14A3A0 };
    ui_color c = t->kind == SDT_HELP ? ui_cur_theme.accent : UI_HEX(hues[k % 6]);
    ui_fill_round(g, x, y, size, size, size / 2, c);
    char letter[4] = { t->kind == SDT_HELP ? '?' : (char)k_toupper((uint8_t)t->label[0]), 0 };
    const struct font *f = ui_font(size >= 48 ? UI_FONT_TITLE : UI_FONT_HEADING);
    int tw = ui_text_width(f, letter, -1);
    ui_text(g, f, x + (size - tw) / 2, y + (size - f->line_h) / 2, letter, -1, UI_HEX(0xFFFFFF));
}

/* ------------------------------------------------------------------ Home on the desktop */
#define H_TILE 1
#define H_SMALLER 2
#define H_LARGER 3
#define H_TOPIC 4
#define H_BACK 5
struct hitem { int kind, arg; struct ui_rect r; };
static struct hitem hit[SD_TILES + 12];
static int nhit, h_hot = -1, h_press = -1, help_page = -1;
static char clock_shown[32];

static void hadd(int kind, int arg, int x, int y, int w, int h)
{
    if (nhit < (int)(sizeof hit / sizeof hit[0])) hit[nhit++] = (struct hitem){ kind, arg, { x, y, w, h } };
}

static const char *size_word(int pct)
{
    return pct >= 200 ? "Biggest" : pct >= 175 ? "Very large" : pct >= 150 ? "Larger" : pct >= 125 ? "Large" : "Normal";
}

static void when(char *clk, size_t ccap, char *day, size_t dcap)
{
    static const char *const days[] = { "Sunday", "Monday", "Tuesday", "Wednesday", "Thursday", "Friday", "Saturday" };
    static const char *const mons[] = { "January", "February", "March", "April", "May", "June", "July", "August", "September",
                                        "October", "November", "December" };
    struct clock_tm tm;
    clock_localtime((int64_t)(clock_time_ms() / 1000), &tm);
    strlcpy(clk, sh_tray.clock[0] ? sh_tray.clock : "", ccap);       /* the taskbar's, in the computer's 12/24 h choice */
    if (!clk[0]) ksnprintf(clk, ccap, "%d:%02d", tm.hour, tm.min);
    if (tm.year < 2000) { day[0] = 0; return; }                    /* the clock is not set yet */
    ksnprintf(day, dcap, "%s, %d %s", days[tm.wday % 7], tm.mday, mons[(tm.mon + 11) % 12]);
}

static void button(ui_gc *g, const struct ui_rect *r, const char *label, int hot, int pressed, int big)
{
    ui_color text = ui_color_of(UI_C_TEXT);
    ui_color bg = pressed ? gfx_alpha(ui_cur_theme.accent, 200) : hot ? gfx_alpha(ui_cur_theme.accent, 120) : ui_color_of(UI_C_RAISED);
    ui_fill_round(g, r->x, r->y, r->w, r->h, 12, bg | 0xFF000000u);
    ui_frame_round(g, r->x, r->y, r->w, r->h, 12, 2, ui_cur_theme.accent);
    const struct font *f = ui_font(big ? UI_FONT_HEADING : UI_FONT_BOLD);
    struct ui_rect tr = *r;
    ui_text_box(g, f, tr, label, text, UI_ALIGN_CENTER | UI_VALIGN_MIDDLE | UI_TEXT_ELLIPSIS);
}

static void panel(ui_gc *g, int x, int y, int w, int h)
{
    ui_fill_round(g, x, y, w, h, 20, UI_TINT_A(UI_T_PANEL, ui_cur_theme.dark ? 225 : 235));
    ui_frame_round(g, x, y, w, h, 20, 1, ui_color_of(UI_C_BORDER));
}

/* the Help pages: short, in large print */
static const char *const topics[] = { "Open the internet", "Make text bigger", "Close a window", "Turn the computer off" };
static const char *const pages[] = {
    "Click the Internet picture on Home. The web page opens over the whole screen.\n\n"
    "To come back to Home, click Home at the bottom left of the screen.",
    "On Home, click Larger at the top right. Everything on the screen grows.\n\n"
    "Click Smaller to make it smaller again. You can do this as often as you like.",
    "Click Close at the top right of the window.\n\n"
    "If something in it is not saved yet, the computer asks you first. Nothing is lost by one click.",
    "Click Start at the bottom left, then Shut down.\n\n"
    "Wait until the screen is dark before you switch off the power at the wall.",
};
#define NTOPIC 4

static void help_paint(ui_gc *g, int W, int H)
{
    const struct font *ft = ui_font(UI_FONT_TITLE), *fh = ui_font(UI_FONT_HEADING);
    ui_color text = ui_color_of(UI_C_TEXT);
    int m = 24, px = m, py = m, pw = W - 2 * m, ph = H - 2 * m;
    panel(g, px, py, pw, ph);
    ui_text(g, ft, px + 28, py + 18, "Help", -1, text);
    int bh = fh->line_h + 26, by = py + 30 + ft->line_h, lw = pw / 3 < 330 ? pw / 3 : 330;
    for (int i = 0; i < NTOPIC; i++) {
        struct ui_rect r = { px + 24, by + i * (bh + 12), lw, bh };
        int k = nhit;
        hadd(H_TOPIC, i, r.x, r.y, r.w, r.h);
        int sel = i == help_page;
        ui_fill_round(g, r.x, r.y, r.w, r.h, 12, sel ? (ui_cur_theme.accent | 0xFF000000u) :
                      h_hot == k ? gfx_alpha(ui_cur_theme.accent, 110) : ui_color_of(UI_C_RAISED));
        struct ui_rect tr = { r.x + 16, r.y, r.w - 24, r.h };
        ui_text_box(g, ui_font(UI_FONT_BOLD), tr, topics[i], sel ? UI_HEX(0xFFFFFF) : text, UI_VALIGN_MIDDLE | UI_TEXT_ELLIPSIS);
    }
    int tx = px + 24 + lw + 32, tw = px + pw - 28 - tx;
    ui_text(g, fh, tx, by, topics[help_page], -1, ui_cur_theme.accent);
    struct ui_rect tr = { tx, by + fh->line_h + 18, tw, ph - (by + fh->line_h + 18 - py) - bh - 40 };
    ui_text_box(g, fh, tr, pages[help_page], text, UI_TEXT_WRAP);
    struct ui_rect back = { px + pw - 24 - 260, py + ph - 24 - bh, 260, bh };
    int k = nhit;
    hadd(H_BACK, 0, back.x, back.y, back.w, back.h);
    button(g, &back, "Back to Home", h_hot == k, h_press == k, 1);
}

void home_paint(ui_gc *g, int W, int H)
{
    nhit = 0;
    if (help_page >= 0) { help_paint(g, W, H); return; }
    const struct font *ft = ui_font(UI_FONT_TITLE), *fh = ui_font(UI_FONT_HEADING), *fb = ui_font(UI_FONT_BOLD);
    ui_color text = ui_color_of(UI_C_TEXT), dim = ui_color_of(UI_C_TEXT_DIM);
    int m = 24;
    char clk[32], day[64];
    when(clk, sizeof clk, day, sizeof day);
    strlcpy(clock_shown, clk, sizeof clock_shown);
    /* the clock, the day and Text size */
    int hh = ft->line_h + fh->line_h + 36;
    panel(g, m, m, W - 2 * m, hh);
    ui_text(g, ft, m + 28, m + 14, clk, -1, text);
    ui_text(g, fh, m + 28, m + 18 + ft->line_h, day, -1, text);
    int bw = 150, bh = fh->line_h + 22, bx = W - m - 24 - 2 * bw - 14, by = m + hh - 18 - bh;
    char sz[48];
    ksnprintf(sz, sizeof sz, "Text size: %s", size_word(ui_scale()));
    ui_text(g, fb, bx, by - fb->line_h - 8, sz, -1, dim);
    struct ui_rect rs = { bx, by, bw, bh }, rl = { bx + bw + 14, by, bw, bh };
    int k = nhit;
    hadd(H_SMALLER, 0, rs.x, rs.y, rs.w, rs.h);
    button(g, &rs, "Smaller", h_hot == k, h_press == k, 1);
    k = nhit;
    hadd(H_LARGER, 0, rl.x, rl.y, rl.w, rl.h);
    button(g, &rl, "Larger", h_hot == k, h_press == k, 1);
    /* the tiles */
    int n = sh_sd.ntiles;
    if (!n) return;
    int y0 = m + hh + 20, avail = H - y0 - m, gap = 20;
    int rows = n <= 4 ? 1 : n <= 8 ? 2 : 3, cols = (n + rows - 1) / rows;
    int tw = (W - 2 * m - (cols - 1) * gap) / cols, th = (avail - (rows - 1) * gap) / rows;
    if (tw > 280) tw = 280;
    if (th > 200) th = 200;
    if (th < fh->line_h + 60) th = fh->line_h + 60;
    int gx = (W - (cols * tw + (cols - 1) * gap)) / 2;
    int isz = th - fh->line_h - 44 >= 64 ? 64 : 48;
    for (int i = 0; i < n; i++) {
        int c = i % cols, r = i / cols;
        int x = gx + c * (tw + gap), y = y0 + r * (th + gap);
        k = nhit;
        hadd(H_TILE, i, x, y, tw, th);
        int hot = h_hot == k, pr = h_press == k && hot;
        ui_fill_round(g, x, y, tw, th, 20, pr ? (gfx_alpha(ui_cur_theme.accent, 255) | 0xFF000000u) :
                      hot ? gfx_lerp(ui_color_of(UI_C_WINDOW), ui_cur_theme.accent, 70) | 0xFF000000u : ui_color_of(UI_C_WINDOW) | 0xFF000000u);
        ui_frame_round(g, x, y, tw, th, 20, hot ? 3 : 2, hot ? ui_cur_theme.accent : ui_color_of(UI_C_BORDER));
        int iy = y + (th - isz - fh->line_h - 16) / 2;
        home_tile_icon(g, i, isz, x + (tw - isz) / 2, iy);
        struct ui_rect lr = { x + 8, iy + isz + 12, tw - 16, fh->line_h + 4 };
        ui_text_box(g, fh, lr, sh_sd.t[i].label, pr ? UI_HEX(0xFFFFFF) : text, UI_ALIGN_CENTER | UI_TEXT_ELLIPSIS);
    }
}

/* the clock changed: Home again (dv_shell.c's loop, once a second at most) */
void home_tick(void)
{
    static uint64_t at;
    if (!sh_simple_on || help_page >= 0 || wm_now() < at) return;
    at = wm_now() + 1000;
    if (strcmp(clock_shown, sh_tray.clock)) desk_repaint();
}

static void text_size(int d)
{
    static const int steps[] = { 100, 125, 150, 175, 200 };
    int cur = ui_scale(), i = 0;
    for (int k = 0; k < 5; k++) if (steps[k] <= cur) i = k;
    int j = i + d;
    if (j < 0 || j > 4) return;
    int pct = steps[j];
    int rc = acct_scale_set_current(pct);
    if (rc == -ENOENT) rc = ui_scale_write(pct);                   /* a computer without accounts: the machine's */
    ui_mk("home: text size %d (%d)", pct, rc);
    simple_check(0);
}

void home_help(int page)
{
    if (!sh_simple_on) { sh_launch("settings", 0); return; }
    sh_wm_min_all();
    help_page = page < 0 || page >= NTOPIC ? 0 : page;
    h_hot = h_press = -1;
    ui_mk("home: help %d", help_page + 1);
    desk_repaint();
}

/* the taskbar's Home: every window down, Help closed */
void home_show(void)
{
    sh_wm_min_all();
    if (help_page >= 0) { help_page = -1; desk_repaint(); }
    ui_mk("home: shown");
}

static void activate(const struct hitem *it)
{
    switch (it->kind) {
    case H_TILE: home_tile_open(it->arg); break;
    case H_SMALLER: text_size(-1); break;
    case H_LARGER: text_size(1); break;
    case H_TOPIC: help_page = it->arg; ui_mk("home: help %d", help_page + 1); desk_repaint(); break;
    case H_BACK: help_page = -1; desk_repaint(); break;
    }
}

/* the pointer on Home: 1 when it was Home's (a click opens at once: one click, never two) */
int home_mouse(const struct input_event *ev, int x, int y)
{
    if (!sh_simple_on) return 0;
    int h = -1;
    for (int i = 0; i < nhit; i++) if (ui_rect_hit(&hit[i].r, x, y)) h = i;
    int repaint = h != h_hot;
    h_hot = h;
    uint8_t down = ev->mouse.changed & ev->mouse.buttons & INPUT_BTN_LEFT, up = ev->mouse.changed & ~ev->mouse.buttons & INPUT_BTN_LEFT;
    if (down) { h_press = h; repaint = 1; }
    if (up) {
        int p = h_press;
        h_press = -1;
        repaint = 1;
        if (p >= 0 && p == h) { struct hitem it = hit[p]; desk_repaint(); activate(&it); return 1; }
    }
    if (repaint) desk_repaint();
    return 1;
}

void home_leave(void)
{
    if (h_hot < 0 && h_press < 0) return;
    h_hot = h_press = -1;
    desk_repaint();
}
