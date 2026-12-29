/* pg_displays.c -- Settings > Displays (`dv-settings displays`): several monitors (docs/multi-monitor.md).
 *
 * What it reads:  /proc/driver/nvidia/heads (nvidia-heads.ko: every display of the card, "connected", the monitor's maker,
 *                 the heads that are up with their modes, "modes NAME WxH@mHz[*] ..." in stage 2), /etc/devios/outputs.conf
 *                 (the places), /etc/devios/nvidia-heads.on (stage, console, "mode NAME WxH@HZ", "off NAME").
 * What it writes: outputs.conf on Apply, then "outputs" to the compositor's socket (it sets the outputs up again, the programs
 *                 stay); nvidia-heads.on when the switch, a mode, on/off or the main screen changed (counts at the next start).
 *                 15 s "Keep these display settings?" puts both files back when nobody answers.
 * Without nvidia-heads.ko it shows the one screen the kernel has.
 *
 * The shell (taskbar, Start menu) draws at the desktop's 0,0, so the main screen is always the top-left one here: it stays
 * at 0,0, the others are placed right of it and below it (docs/multi-monitor.md, "The shell's place").  The main screen may
 * have any of its sizes (dv-compositor gives the shell its size).  The console, the monitor that shows the kernel's own
 * screen (the start, the panic screen, Recovery) at the kernel's size, is chosen here (pick_console): the main screen when it
 * runs at that size, else the monitor the firmware lit, else another one that can.  A change that needs the heads taken
 * again (nvidia-heads.on: the next start) writes its layout to outputs.conf.next, which dv-compositor takes once the heads
 * fit it, so the monitors in use do not go dark meanwhile. */
#include "set.h"
#include "../login/login_auth.h"
#include "devshell.h"

#define HEADS   "/proc/driver/nvidia/heads"
#define OUTCONF "/etc/devios/outputs.conf"
#define ONFILE  "/etc/devios/nvidia-heads.on"
#define OUTNEXT "/etc/devios/outputs.conf.next"
#define MAXM    8
#define MAXMODE 24

enum { ID_ARR = 1, ID_MULTI, ID_MON, ID_ON, ID_RES, ID_HZ, ID_MAIN, ID_APPLY, ID_UNDO };

struct mode { int w, h, mhz, pref; };
struct mon {
    char name[16], mfr[4];
    int on, up, console, primary, lit;      /* up: a head shows it now; console: it shows the kernel's own screen; lit: the firmware's */
    int w, h, mhz;                          /* the mode chosen */
    int x, y;                               /* its place on the desktop */
    int nm;
    struct mode m[MAXMODE];
};
static struct mon M[MAXM];
static int nmon, have_card, stage, asked_stage, multi, dirty, sel, empty_conn;
static int kw, kh;                          /* the kernel's screen */
static uint64_t read_t;
static char was_out[2048], was_on[1024], was_next[2048];   /* the files before Apply, for "keep" */
static int was_out_there, was_on_there, was_next_there, keep_open;

/* ------------------------------------------------------------ names */
static const char *maker(const char *m)
{
    static const char *const t[][2] = { { "GSM", "LG" }, { "ONN", "onn" }, { "SAM", "Samsung" }, { "DEL", "Dell" }, { "ACR", "Acer" },
        { "AUS", "ASUS" }, { "BNQ", "BenQ" }, { "HWP", "HP" }, { "LEN", "Lenovo" }, { "AOC", "AOC" }, { "PHL", "Philips" },
        { "VSC", "ViewSonic" }, { "MSI", "MSI" }, { "GBT", "Gigabyte" }, { "SNY", "Sony" }, { "HPN", "HP" }, { "AOU", "AU Optronics" } };
    if (!m || !m[0] || !strcmp(m, "-")) return "Monitor";
    for (unsigned i = 0; i < KARRAY_SIZE(t); i++) if (!strcmp(t[i][0], m)) return t[i][1];
    return m;
}
static const char *conn_name(const char *n)                     /* "HDMI-A-2" -> "HDMI 2", "DP-1" -> "DisplayPort 1" */
{
    static char b[24];
    if (!strncmp(n, "HDMI-A-", 7)) ksnprintf(b, sizeof b, "HDMI %s", n + 7);
    else if (!strncmp(n, "DP-", 3)) ksnprintf(b, sizeof b, "DisplayPort %s", n + 3);
    else if (!strncmp(n, "DVI-D-", 6)) ksnprintf(b, sizeof b, "DVI %s", n + 6);
    else strlcpy(b, n, sizeof b);
    return b;
}
static int hz_of(int mhz) { return (mhz + 500) / 1000; }
static struct mon *mon_of(const char *name) { for (int i = 0; i < nmon; i++) if (!strcmp(M[i].name, name)) return &M[i]; return 0; }
static void best_hz(struct mon *m);
static int primary_i(void) { for (int i = 0; i < nmon; i++) if (M[i].primary) return i; return 0; }

/* ------------------------------------------------------------ reading what is there */
static int words(char *l, char **w, int max)
{
    int n = 0;
    while (*l && n < max) {
        while (*l == ' ' || *l == '\t') *l++ = 0;
        if (!*l) break;
        w[n++] = l;
        while (*l && *l != ' ' && *l != '\t') l++;
    }
    return n;
}
static int wxh(const char *s, int *w, int *h, int *r)          /* "WxH" or "WxH@R" */
{
    char *e;
    *w = (int)kstrtol(s, &e, 10);
    if (*e != 'x') return -1;
    *h = (int)kstrtol(e + 1, &e, 10);
    if (r) *r = 0;
    if (*e == '@' && r) *r = (int)kstrtol(e + 1, &e, 10);
    return *w >= 320 && *h >= 200 ? 0 : -1;
}
static void add_mode(struct mon *m, int w, int h, int mhz, int pref)
{
    for (int k = 0; k < m->nm; k++) if (m->m[k].w == w && m->m[k].h == h && hz_of(m->m[k].mhz) == hz_of(mhz)) { m->m[k].pref |= pref; return; }
    if (m->nm < MAXMODE) m->m[m->nm++] = (struct mode){ w, h, mhz, pref };
}

static void place_side_by_side(void)
{
    int x = 0, p = primary_i();
    M[p].x = M[p].y = 0;
    if (M[p].on) x = M[p].w;
    for (int i = 0; i < nmon; i++) if (i != p && M[i].on) { M[i].x = x; M[i].y = 0; x += M[i].w; }
}

static void load(void)
{
    char *t = rd(HEADS, 16384), *l, *e, *w[40];
    nmon = 0; have_card = t != 0; stage = asked_stage = 0; empty_conn = 0; kw = kh = 0;
    memset(M, 0, sizeof M);
    for (l = t; l && *l; l = e) {
        if ((e = strchr(l, '\n'))) *e++ = 0;
        int n = words(l, w, 40);
        if (n >= 2 && !strcmp(w[0], "kernel")) { int a, b; if (!wxh(w[1], &a, &b, 0)) { kw = a; kh = b; } }
        else if (n >= 2 && !strcmp(w[0], "stage")) { stage = (int)kstrtol(w[1], 0, 10); if (n >= 5) asked_stage = (int)kstrtol(w[4], 0, 10); }
        else if (n >= 6 && !strcmp(w[0], "display")) {
            if (strcmp(w[3], "connected")) { empty_conn++; continue; }
            if (nmon == MAXM) continue;
            struct mon *m = &M[nmon++];
            int lit = n >= 7 && !strcmp(w[4], "lit"), k = lit ? 5 : 4, ow, oh;
            strlcpy(m->name, w[2], sizeof m->name);
            strlcpy(m->mfr, w[k], sizeof m->mfr);
            m->on = 1;
            m->console = m->lit = lit;                          /* the firmware's: the console unless the file names another */
            if (k + 1 < n && !wxh(w[k + 1], &ow, &oh, 0)) { add_mode(m, ow, oh, 60000, 1); m->w = ow; m->h = oh; m->mhz = 60000; }
        } else if (n >= 5 && !strcmp(w[0], "head")) {
            struct mon *m = mon_of(w[2]);
            int hw, hh;
            if (m && !wxh(w[3], &hw, &hh, 0)) { m->up = 1; m->w = hw; m->h = hh; m->mhz = (int)kstrtol(w[4], 0, 10); add_mode(m, hw, hh, m->mhz, 0); }
        } else if (n >= 3 && !strcmp(w[0], "modes")) {
            struct mon *m = mon_of(w[1]);
            for (int k = 2; m && k < n; k++) {
                int mw, mh, r;
                if (!wxh(w[k], &mw, &mh, &r)) add_mode(m, mw, mh, r, strchr(w[k], '*') != 0);
            }
        }
    }
    kmfree(t);
    if (kw <= 0 || kh <= 0) {                                   /* nvidia-heads before "kernel WxH": /dev/fb's size, else the toolkit's */
        struct fbio_size fs = { 0, 0, 0, 0 };
        int fd = dv_open("/dev/fb", DV_O_CLOEXEC, 0);
        if (fd >= 0) {
            if (dv_syscall(16, fd, FBIO_GETSIZE, (long)&fs, 0, 0, 0) >= 0 && fs.w >= 320 && fs.h >= 200) { kw = fs.w; kh = fs.h; }
            dv_close(fd);
        }
        if (kw <= 0 || kh <= 0) ui_screen_size(&kw, &kh);
    }
    if (!have_card || !nmon) {                                  /* the kernel's one screen */
        if (!nmon) {
            struct mon *m = &M[nmon++];
            strlcpy(m->name, "Screen", sizeof m->name);
            m->on = m->up = m->console = m->primary = 1;
            m->w = kw; m->h = kh; m->mhz = 60000;
            add_mode(m, kw, kh, 60000, 1);
        }
        multi = 0;
        return;
    }
    /* nvidia-heads.on: the switch, the console, the modes asked for, the ones switched off */
    char *o = rd(ONFILE, 4096), *pend = rd(OUTNEXT, 16384);  /* pend: a layout waiting for the next start shows here */
    multi = o != 0;
    char con[16] = "";
    for (l = o; l && *l; l = e) {
        if ((e = strchr(l, '\n'))) *e++ = 0;
        int n = words(l, w, 4);
        if (n == 2 && !strcmp(w[0], "console")) strlcpy(con, w[1], sizeof con);
        else if (n == 2 && !strcmp(w[0], "off")) { struct mon *m = mon_of(w[1]); if (m) m->on = 0; }
        else if (n == 3 && !strcmp(w[0], "mode")) {
            struct mon *m = mon_of(w[1]);
            int mw, mh, r;
            if (m && (!m->up || pend) && !wxh(w[2], &mw, &mh, &r)) { m->w = mw; m->h = mh; m->mhz = r ? r * 1000 : m->mhz; }
        }
    }
    kmfree(o);
    if (con[0] && mon_of(con)) for (int i = 0; i < nmon; i++) M[i].console = !strcmp(M[i].name, con);
    int nc = 0;
    for (int i = 0; i < nmon; i++) nc += M[i].console;
    if (nc != 1) for (int i = 0; i < nmon; i++) M[i].console = i == 0;
    for (int i = 0; i < nmon; i++) if (M[i].console && kw > 0 && kh > 0 && M[i].w != kw) { M[i].w = kw; M[i].h = kh; best_hz(&M[i]); }
    /* outputs.conf: places and the main screen; without it side by side, the console first (as the compositor does) */
    for (int i = 0; i < nmon; i++) M[i].primary = M[i].console;
    char *c = pend ? pend : rd(OUTCONF, 16384);
    int placed = 0;
    if (c) {
        int prim = -1;
        for (int i = 0; i < nmon; i++) M[i].x = M[i].y = -1;
        for (l = c; *l; l = e) {
            if ((e = strchr(l, '\n'))) *e++ = 0;
            else e = l + strlen(l);
            char *h = strchr(l, '#');
            if (h) *h = 0;
            int n = words(l, w, 8), gw, gh;
            if (n < 2) continue;
            struct mon *m = mon_of(w[0]);
            char *p1 = strchr(w[1], '+');
            if (!m || !p1 || wxh(w[1], &gw, &gh, 0)) continue;
            char *p2;
            m->x = (int)kstrtol(p1 + 1, &p2, 10);
            m->y = *p2 == '+' ? (int)kstrtol(p2 + 1, 0, 10) : 0;
            placed++;
            for (int k = 2; k < n; k++) {
                if (!strcmp(w[k], "primary")) prim = (int)(m - M);
                else if (!strncmp(w[k], "hz=", 3) && !m->up) m->mhz = (int)kstrtol(w[k] + 3, 0, 10) * 1000;
            }
        }
        if (prim >= 0) for (int i = 0; i < nmon; i++) M[i].primary = i == prim;
        for (int i = 0; i < nmon; i++) if (M[i].on && M[i].x < 0) M[i].on = 0;    /* not in the layout: dark */
        if (placed) {                                           /* the main screen at 0,0, as the compositor puts it */
            int p = primary_i(), dx = M[p].x, dy = M[p].y;
            for (int i = 0; i < nmon; i++) if (M[i].x >= 0) { M[i].x -= dx; M[i].y -= dy; }
        }
        kmfree(c);
    }
    if (!placed) { for (int i = 0; i < nmon; i++) if (M[i].x < 0) M[i].x = M[i].y = 0; place_side_by_side(); }
    for (int i = 0; i < nmon; i++) {
        if (M[i].x >= 0 && M[i].y >= 0) continue;
        if (M[i].on) placed = -1;                               /* left of or above the main screen: side by side instead */
        M[i].x = M[i].y = 0;
    }
    if (placed < 0) place_side_by_side();
    if (sel >= nmon) sel = 0;
}

/* ------------------------------------------------------------ the layout's rules */
static int overlaps(int i)
{
    for (int j = 0; j < nmon; j++) {
        if (j == i || !M[j].on) continue;
        if (M[i].x < M[j].x + M[j].w && M[j].x < M[i].x + M[i].w && M[i].y < M[j].y + M[j].h && M[j].y < M[i].y + M[i].h) return 1;
    }
    return 0;
}
static int touches(int i)                                       /* shares an edge with another (no screen floats alone) */
{
    for (int j = 0; j < nmon; j++) {
        if (j == i || !M[j].on) continue;
        int hx = M[i].x <= M[j].x + M[j].w && M[j].x <= M[i].x + M[i].w;
        int vy = M[i].y <= M[j].y + M[j].h && M[j].y <= M[i].y + M[i].h;
        if ((hx && (M[i].y == M[j].y + M[j].h || M[j].y == M[i].y + M[i].h)) || (vy && (M[i].x == M[j].x + M[j].w || M[j].x == M[i].x + M[i].w))) return 1;
    }
    return 0;
}
/* a monitor somewhere free, right of everything */
static void put_right(int i)
{
    int x = 0;
    for (int j = 0; j < nmon; j++) if (j != i && M[j].on && M[j].x + M[j].w > x && !M[j].y) x = M[j].x + M[j].w;
    M[i].x = x; M[i].y = 0;
}
/* everything to the right of and below the main screen (at 0,0), nothing on top of another */
static void tidy(void)
{
    int p = primary_i();
    M[p].x = M[p].y = 0;
    for (int i = 0; i < nmon; i++) {
        if (i == p || !M[i].on) continue;
        if (M[i].x < 0) M[i].x = 0;
        if (M[i].y < 0) M[i].y = 0;
        if (overlaps(i)) put_right(i);
    }
}

/* a monitor gets another size: the ones right of it and below it move with its edges, so the order stays */
static void resize_mon(int i, int w, int h)
{
    int rx = M[i].x + M[i].w, by = M[i].y + M[i].h, dw = w - M[i].w, dh = h - M[i].h;
    for (int j = 0; j < nmon; j++) {
        if (j == i) continue;
        if (M[j].x >= rx) M[j].x += dw;
        if (M[j].y >= by) M[j].y += dh;
    }
    M[i].w = w;
    M[i].h = h;
}
static void best_hz(struct mon *m)                              /* its preferred refresh at its size, else the highest */
{
    int best = 0, bm = 0;
    for (int k = 0; k < m->nm; k++) if (m->m[k].w == m->w && m->m[k].h == m->h && (m->m[k].pref || (!best && m->m[k].mhz > bm))) { bm = m->m[k].mhz; best = m->m[k].pref; }
    if (bm) m->mhz = bm;
}
static int has_size(const struct mon *m, int w, int h)
{
    for (int k = 0; k < m->nm; k++) if (m->m[k].w == w && m->m[k].h == h) return 1;
    return 0;
}
/* the console: shows the kernel's own screen at kw x kh (nvidia-heads gives it that mode).  The main screen when it runs at
 * that size; else a monitor that does, the firmware's first; else one that can (it gets that size); else the main screen
 * after all (it gets the kernel's size, as before) */
static void pick_console(void)
{
    int p = primary_i(), c = -1;
    if (kw <= 0 || kh <= 0 || nmon < 2) c = p;
    else if (M[p].w == kw && M[p].h == kh) c = p;
    for (int pass = 0; c < 0 && pass < 4; pass++)
        for (int i = 0; i < nmon && c < 0; i++) {
            if (i == p || !M[i].on) continue;
            int at = M[i].w == kw && M[i].h == kh, can = has_size(&M[i], kw, kh);
            if ((pass == 0 && at && M[i].lit) || (pass == 1 && at) || (pass == 2 && can && M[i].lit) || (pass == 3 && can)) c = i;
        }
    if (c < 0) c = p;
    for (int i = 0; i < nmon; i++) M[i].console = i == c;
    if (kw > 0 && kh > 0 && (M[c].w != kw || M[c].h != kh)) { resize_mon(c, kw, kh); best_hz(&M[c]); }
}

/* ------------------------------------------------------------ the drawing */
static int drag = -1, drag_dx, drag_dy, drag_ox, drag_oy;
static int64_t sc_num = 1, sc_den = 10;                         /* screen pixels to canvas pixels */
static int org_x, org_y;                                        /* where 0,0 of the desktop is drawn */
static void scale_for(struct ui_rect a)
{
    int bw = 1, bh = 1;
    for (int i = 0; i < nmon; i++) if (M[i].on) {
        if (M[i].x + M[i].w > bw) bw = M[i].x + M[i].w;
        if (M[i].y + M[i].h > bh) bh = M[i].y + M[i].h;
    }
    bw += 1600; bh += 600;                                      /* room to put one more at the right or below */
    int aw = a.w - 32, ah = a.h - 32;
    if ((int64_t)aw * bh < (int64_t)ah * bw) { sc_num = aw; sc_den = bw; } else { sc_num = ah; sc_den = bh; }
    if (sc_num <= 0) sc_num = 1;
    org_x = a.x + 16; org_y = a.y + 16;
}
static struct ui_rect box(int i)
{
    return (struct ui_rect){ org_x + (int)(M[i].x * sc_num / sc_den), org_y + (int)(M[i].y * sc_num / sc_den),
                             (int)(M[i].w * sc_num / sc_den) - 4, (int)(M[i].h * sc_num / sc_den) - 4 };
}
static void paint(ui_gc *g, struct ui_rect a)
{
    const struct font *b = ui_font(UI_FONT_BOLD), *s = ui_font(UI_FONT_SMALL);
    ui_color acc = ui_color_of(UI_C_ACCENT);
    ui_fill_round(g, a.x, a.y, a.w, a.h, 8, ui_color_of(UI_C_WINDOW));
    if (drag < 0) scale_for(a);
    for (int i = 0; i < nmon; i++) {
        if (!M[i].on) continue;
        struct ui_rect r = box(i);
        ui_fill_round(g, r.x, r.y, r.w, r.h, 6, i == sel ? gfx_alpha(acc, 90) : ui_color_of(UI_C_RAISED));
        ui_frame_round(g, r.x, r.y, r.w, r.h, 6, i == sel ? 3 : 1, i == sel ? acc : ui_color_of(UI_C_BORDER));
        if (M[i].primary) ui_fill_round(g, r.x + 6, r.y + r.h - 12, r.w - 12, 6, 3, acc);   /* the taskbar */
        char n[8];
        ksnprintf(n, sizeof n, "%d", i + 1);
        int fh = ui_font_height(b), tw = ui_text_width(b, n, -1);
        ui_text(g, b, r.x + (r.w - tw) / 2, r.y + r.h / 2 - fh, n, -1, ui_color_of(UI_C_TEXT));
        ui_text_box(g, s, (struct ui_rect){ r.x + 4, r.y + r.h / 2 + 2, r.w - 8, ui_font_height(s) }, maker(M[i].mfr), ui_color_of(UI_C_TEXT_DIM),
                    UI_ALIGN_CENTER | UI_TEXT_ELLIPSIS);
    }
}
static int at(int x, int y)
{
    for (int i = nmon - 1; i >= 0; i--) {
        if (!M[i].on) continue;
        struct ui_rect r = box(i);
        if (x >= r.x && x < r.x + r.w && y >= r.y && y < r.y + r.h) return i;
    }
    return -1;
}
/* the dropped monitor's edges onto the others' edges when they are near (in screen pixels) */
static void snap(int i)
{
    int near = (int)(24 * sc_den / sc_num), bx = near + 1, by = near + 1, sx = M[i].x, sy = M[i].y;
    for (int j = 0; j < nmon; j++) {
        if (j == i || !M[j].on) continue;
        int xs[4] = { M[j].x + M[j].w, M[j].x - M[i].w, M[j].x, M[j].x + M[j].w - M[i].w };
        int ys[4] = { M[j].y + M[j].h, M[j].y - M[i].h, M[j].y, M[j].y + M[j].h - M[i].h };
        for (int k = 0; k < 4; k++) {
            int dx = xs[k] - M[i].x, dy = ys[k] - M[i].y;
            if (dx < 0) dx = -dx;
            if (dy < 0) dy = -dy;
            if (dx < bx) { bx = dx; sx = xs[k]; }
            if (dy < by) { by = dy; sy = ys[k]; }
        }
    }
    M[i].x = sx < 0 ? 0 : sx;
    M[i].y = sy < 0 ? 0 : sy;
}
static void mouse(int what, int x, int y, struct ui_rect a)
{
    (void)a;
    if (what == 0) {
        int i = at(x, y);
        if (i < 0) return;
        sel = i;
        if (M[i].primary) { drag = -1; return; }                /* the main screen stays at the top left */
        drag = i;
        drag_ox = M[i].x; drag_oy = M[i].y;
        drag_dx = x; drag_dy = y;
        return;
    }
    if (drag < 0) return;
    int nx = drag_ox + (int)((x - drag_dx) * sc_den / sc_num), ny = drag_oy + (int)((y - drag_dy) * sc_den / sc_num);
    M[drag].x = nx < 0 ? 0 : nx;
    M[drag].y = ny < 0 ? 0 : ny;
    if (what == 2) {
        snap(drag);
        if (overlaps(drag) || !touches(drag)) { M[drag].x = drag_ox; M[drag].y = drag_oy; }   /* not there: back where it was */
        else if (M[drag].x != drag_ox || M[drag].y != drag_oy) {
            dirty = 1;
            klog(KLOG_INFO, "settings: display %d moved to %d,%d", drag + 1, M[drag].x, M[drag].y);
        }
        drag = -1;
    }
}
static const struct f_drawn arr = { paint, mouse };

/* ------------------------------------------------------------ writing */
static void out_text(char *b, size_t cap)
{
    size_t n = 0;
    n += (size_t)ksnprintf(b + n, cap - n, "# Settings > Displays: NAME WxH+X+Y dev|fb [primary] [hz=N] (docs/multi-monitor.md)\n");
    /* the console shows the kernel's own screen, drawn through /dev/fb at the kernel's size (pick_console gave it that size);
     * every other monitor is one of the card's pictures at its own size, the main screen too */
    for (int i = 0; i < nmon && n < cap; i++) {
        if (!M[i].on) continue;
        n += (size_t)ksnprintf(b + n, cap - n, "%s %dx%d+%d+%d %s%s hz=%d\n", M[i].name, M[i].w, M[i].h, M[i].x, M[i].y,
                               M[i].console ? "fb" : "dev", M[i].primary ? " primary" : "", hz_of(M[i].mhz) < 20 ? 60 : hz_of(M[i].mhz));
    }
}
static void on_text(char *b, size_t cap)
{
    size_t n = 0;
    int c = 0;
    for (int i = 0; i < nmon; i++) if (M[i].console) c = i;
    n += (size_t)ksnprintf(b + n, cap - n, "# Settings > Displays: every monitor on the NVIDIA card (docs/multi-monitor.md)\nstage 2\nconsole %s\n", M[c].name);
    for (int i = 0; i < nmon && n < cap; i++) {
        if (!M[i].on) n += (size_t)ksnprintf(b + n, cap - n, "off %s\n", M[i].name);
        else if (!M[i].console) n += (size_t)ksnprintf(b + n, cap - n, "mode %s %dx%d@%d\n", M[i].name, M[i].w, M[i].h, hz_of(M[i].mhz));
    }
}
static void put_back(const char *path, const char *text, int there)
{
    if (there) save(path, text, 0644);
    else dv_unlink(path);
}
static void undo(void)
{
    put_back(OUTCONF, was_out, was_out_there);
    put_back(ONFILE, was_on, was_on_there);
    put_back(OUTNEXT, was_next, was_next_there);
    la_ask("outputs");
    keep_open = 0;
    dirty = 0;
    read_t = 0;
    klog(KLOG_INFO, "settings: displays put back");
}
static void kept(void) { keep_open = 0; klog(KLOG_INFO, "settings: displays kept"); }

static void remember(void)
{
    char *t = rd(OUTCONF, sizeof was_out - 1);
    was_out_there = t != 0;
    strlcpy(was_out, t ? t : "", sizeof was_out);
    kmfree(t);
    t = rd(ONFILE, sizeof was_on - 1);
    was_on_there = t != 0;
    strlcpy(was_on, t ? t : "", sizeof was_on);
    kmfree(t);
    t = rd(OUTNEXT, sizeof was_next - 1);
    was_next_there = t != 0;
    strlcpy(was_next, t ? t : "", sizeof was_next);
    kmfree(t);
}

static void apply(void)
{
    static char b[2048], o[1024];
    pick_console();
    tidy();
    remember();
    out_text(b, sizeof b);
    int r = 0, restart = 0;
    if (multi) {
        on_text(o, sizeof o);
        restart = strcmp(o, was_on) != 0 || was_next_there;    /* a layout still waiting for its heads keeps waiting */
        if (strcmp(o, was_on)) r = save(ONFILE, o, 0644);
    }
    /* the heads change at the next start: the layout waits for them (dv-compositor takes outputs.conf.next when they fit) */
    if (!r) r = save(restart ? OUTNEXT : OUTCONF, b, 0644);
    if (!r && !restart) dv_unlink(OUTNEXT);
    cmd_say("displays", r);
    if (r < 0) return;
    int a = la_ask("outputs");                                  /* the compositor sets the outputs up again (it also sees the file in 1 s) */
    klog(KLOG_INFO, "settings: displays applied (%d on, compositor %s%s)", nmon, a < 0 ? "not asked" : "asked", restart ? ", the rest at the next start" : "");
    dirty = 0;
    read_t = 0;
    keep_open = 1;
    set_keep(restart ? "Keep these display settings? Resolutions and the main screen's own picture change at the next start."
                     : "Keep these display settings?", undo, kept);
}

static void multi_set(int on)
{
    remember();
    if (on) {
        static char o[1024];
        int r;
        on_text(o, sizeof o);
        r = save(ONFILE, o, 0644);
        cmd_say("several monitors on", r);
        if (!r) ui_message_box(set_win, "Displays", "Every monitor on the NVIDIA card lights at the next start of the computer.", UI_ICON_INFO, 0, 0, 0);
    } else {
        int r = dv_unlink(ONFILE);
        cmd_say("several monitors off", r == -2 ? 0 : r);
        ui_message_box(set_win, "Displays", "One monitor again after a restart of the computer.", UI_ICON_INFO, 0, 0, 0);
    }
    read_t = 0;
}

/* ------------------------------------------------------------ the page */
static const char *res_opt[MAXMODE], *hz_opt[MAXMODE];
static char res_txt[MAXMODE][24], hz_txt[MAXMODE][16];
static int res_w[MAXMODE], res_h[MAXMODE], hz_v[MAXMODE], nres, nhz;

static void build(void)
{
    char b[200], n[96];
    uint64_t now = clock_ms();
    if (!dirty && !keep_open && drag < 0 && (!read_t || now - read_t > 2000)) { load(); read_t = now; }
    int canmove = have_card && multi && stage >= 2;
    f_head("Arrangement");
    f_draw(ID_ARR, 260, &arr, (int)(sel * 7919 + M[sel].x * 31 + M[sel].y + nmon * 101 + dirty + 2 * primary_i()));
    if (canmove) f_note("Drag a monitor to place it beside the others; click one to choose it. The main screen, with the taskbar, stays at the top left.");
    else if (!have_card) f_note("This computer has one screen. Several monitors need an NVIDIA card with its monitors' add-on (nvidia-heads).");
    else if (!multi) f_note("Switch on \"Use multiple monitors\" below: every monitor on the card lights at the next start.");
    else f_note("The monitors light at the next start of the computer; then they can be placed here.");

    if (have_card && nmon) {
        f_head("Several monitors");
        ksnprintf(b, sizeof b, multi ? (stage >= 2 ? "On: %d monitors are lit by the card." : "On, from the next start of the computer.")
                                     : "Off: one monitor, the one the computer starts on. Counts from the next start.", nmon);
        f_switch(ID_MULTI, 0, "Use multiple monitors", b, multi);
        if (multi && asked_stage >= 2 && stage < 2) f_note("The last start with several monitors did not get them lit; the next start tries again.");
    }

    f_head("Monitors");
    for (int i = 0; i < nmon; i++) {
        const struct mon *m = &M[i];
        ksnprintf(n, sizeof n, "%d  %s", i + 1, have_card ? maker(m->mfr) : "Screen");
        ksnprintf(b, sizeof b, "%s%s%d x %d at %d Hz", have_card ? conn_name(m->name) : "", have_card ? ", " : "", m->w, m->h, hz_of(m->mhz));
        f_item(ID_MON, i, 0, n, b, !m->on ? "Off" : m->primary ? "Main screen" : i == sel ? "Chosen" : "", 0, 0, nmon > 1);
    }
    if (empty_conn) {
        ksnprintf(b, sizeof b, "%d more connector%s of the card without a monitor.", empty_conn, empty_conn == 1 ? "" : "s");
        f_note(b);
    }

    if (sel < nmon && have_card) {
        struct mon *m = &M[sel];
        ksnprintf(n, sizeof n, "Monitor %d: %s on %s", sel + 1, maker(m->mfr), conn_name(m->name));
        f_head(n);
        f_switch(ID_ON, 0, "Use this monitor", m->primary ? "The main screen is always on." : "Off: it stays dark and the desktop leaves it.", m->on);
        f_off(!multi || m->primary);
        /* sizes, largest first as the card gives them; the console keeps the kernel's size */
        nres = 0;
        for (int k = 0; k < m->nm && nres < MAXMODE; k++) {
            int d = 0;
            for (int j = 0; j < nres; j++) if (res_w[j] == m->m[k].w && res_h[j] == m->m[k].h) d = 1;
            if (d) continue;
            res_w[nres] = m->m[k].w; res_h[nres] = m->m[k].h;
            ksnprintf(res_txt[nres], sizeof res_txt[nres], "%d x %d%s", m->m[k].w, m->m[k].h, m->m[k].pref ? " (its own)" : "");
            res_opt[nres] = res_txt[nres];
            nres++;
        }
        int rs = -1;
        for (int j = 0; j < nres; j++) if (res_w[j] == m->w && res_h[j] == m->h) rs = j;
        char rh[160];
        if (m->console && !m->primary) ksnprintf(rh, sizeof rh, "It shows the computer's own picture (%d x %d): the start, the panic screen and Recovery.", kw, kh);
        else if (m->console) ksnprintf(rh, sizeof rh, "Another size moves the computer's own picture (%d x %d) to another monitor. Counts at the next start.", kw, kh);
        else ksnprintf(rh, sizeof rh, "Counts at the next start of the computer.");
        f_choice(ID_RES, 0, "Resolution", rh, res_opt, nres, rs);
        f_off(!multi || (m->console && !m->primary) || !m->on);
        nhz = 0;
        for (int k = 0; k < m->nm && nhz < MAXMODE; k++) {
            if (m->m[k].w != m->w || m->m[k].h != m->h) continue;
            hz_v[nhz] = hz_of(m->m[k].mhz);
            ksnprintf(hz_txt[nhz], sizeof hz_txt[nhz], "%d.%02d Hz", m->m[k].mhz / 1000, m->m[k].mhz % 1000 / 10);
            hz_opt[nhz] = hz_txt[nhz];
            nhz++;
        }
        int hs = -1;
        for (int j = 0; j < nhz; j++) if (hz_v[j] == hz_of(m->mhz)) hs = j;
        f_choice(ID_HZ, 0, "Refresh rate", 0, hz_opt, nhz, hs);
        f_off(!multi || m->console || !m->on || nhz < 2);
        if (m->primary) f_state(ID_MAIN, "Main screen", "Yes: the taskbar and the Start menu are on this monitor.");
        else {
            f_button(ID_MAIN, 0, "Make this the main screen", "The taskbar moves here; this monitor goes to the top left.", "Make main");
            f_off(!multi || !m->on);
        }
    }
    if (have_card) {
        f_head("Use them");
        f_button(ID_APPLY, 0, "Apply", dirty ? "There are changes that are not in use yet." : "The arrangement in use.", "Apply");
        f_off(!dirty || !multi);
        f_button(ID_UNDO, 0, "Forget the changes", 0, "Forget");
        f_off(!dirty);
    }
}

static void event(int id, int arg, int v)
{
    struct mon *m = sel < nmon ? &M[sel] : 0;
    switch (id) {
    case ID_MULTI: multi_set(v); break;
    case ID_MON: if (arg >= 0 && arg < nmon) sel = arg; break;
    case ID_ON:
        if (!m || m->primary) break;
        m->on = v;
        if (v) { if (overlaps(sel) || !touches(sel)) put_right(sel); }
        pick_console();
        dirty = 1;
        klog(KLOG_INFO, "settings: display %d %s", sel + 1, v ? "on" : "off");
        break;
    case ID_RES:
        if (!m || v < 0 || v >= nres) break;
        resize_mon(sel, res_w[v], res_h[v]);
        best_hz(m);
        pick_console();                                         /* the main screen at another size: the kernel's screen moves */
        tidy();
        dirty = 1;
        klog(KLOG_INFO, "settings: display %d %dx%d", sel + 1, m->w, m->h);
        break;
    case ID_HZ:
        if (!m || v < 0 || v >= nhz) break;
        for (int k = 0; k < m->nm; k++) if (m->m[k].w == m->w && m->m[k].h == m->h && hz_of(m->m[k].mhz) == hz_v[v]) m->mhz = m->m[k].mhz;
        dirty = 1;
        break;
    case ID_MAIN: {
        if (!m || m->primary || !m->on) break;
        int p = primary_i(), ox = m->x, oy = m->y;
        M[p].primary = 0;
        m->primary = 1;
        for (int i = 0; i < nmon; i++) { M[i].x -= ox; M[i].y -= oy; }  /* it goes to 0,0, the others keep their places to it */
        for (int i = 0; i < nmon; i++) if (M[i].on && (M[i].x < 0 || M[i].y < 0)) { M[i].x = M[i].y = 0; put_right(i); }
        pick_console();
        tidy();
        dirty = 1;
        klog(KLOG_INFO, "settings: display %d is the main screen", sel + 1);
        break;
    }
    case ID_APPLY: apply(); break;
    case ID_UNDO: dirty = 0; read_t = 0; break;
    }
}

static void enter(int on) { if (on) { read_t = 0; if (!dirty) sel = 0; } }

const struct page pg_displays = { "displays", "Displays", G_SCREEN, "monitors displays several multiple screens arrange resolution refresh main primary nvidia",
                                  build, event, enter };
