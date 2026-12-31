/* sh_tile.c -- dv-shell's window docking, tiling and tabs (wm-tiling).
 *
 * Docking: a window dragged by its title bar to the edge of a monitor shows where it will go (a see-through panel in
 * the accent) and takes that place when let go: the left or right half, a quarter at a corner, the whole monitor at
 * the top.  At an edge between two monitors (the pointer goes on to the next one) the pointer has to stay a moment
 * (DWELL) before the panel shows, so a window moved across to the next monitor does not dock on the way.  Shift held
 * while dragging leaves it where it is.  While moving or resizing, its edges cling to the
 * monitor's work area and to the edges of the other windows (MAGNET pixels).  A docked window dragged away gets back
 * the size it had before.  Super+Left / Super+Right dock it to a half (once more: back to its own size, or on to the
 * next monitor), Super+Up / Super+Down go on to the quarters, the whole monitor, back, or minimise.
 * Super+Shift+Left / Right (or the window menu's "Move to monitor") take a window to the monitor beside it as it is:
 * docked to the same place there, maximised there, or at the same place in proportion.  When the monitors change
 * (another size, one taken away), the docked and tiled windows take their places again on the monitor they were on,
 * or on the nearest one.
 *
 * Tiling: Super+T (or the window menu) puts the windows of each monitor side by side, none over another; "Keep
 * windows tiled" in the window menu does that again whenever a window comes, goes, is minimised or restored, and a
 * window dropped on another one's place swaps places with it.  The setting is the computer's: /var/lib/devios/shell-tiling.
 *
 * Tabs: a window dropped on another window's title bar (the panel says "Drop here to add as a tab") becomes a tab of
 * it: one frame, the title bar shows a tab for each window, a click on a tab shows that window in the same place
 * (the others are hidden by dv-compositor, SH_WOP_TABHIDE: no task button, not in Alt+Tab).  A tab is dragged along the
 * bar to another place, or out of the bar to be a window again; its x closes that window; Super+PageUp / PageDown go
 * to the tab before or after.  The window menu has "Add a tab" and "Take out of the tabs" too.  A group's windows are
 * written to /tmp/.dv-shell-tabs, so a dv-shell that starts again (an update, a crash) finds its hidden tabs again.
 *
 * The monitors come from dv-compositor (SHE_OUTPUTS, screen pixels, the primary first).  A dv-compositor older than that
 * event (a new one waits for a restart while Wayland programs are open) sends none: then they are read from
 * /etc/devios/outputs.conf as dv-compositor reads it (comp_out.c), when its primary is the shell's screen; without such
 * a file the shell's own screen is the one monitor, and a drag beyond it never docks to its edge at once.  Everything
 * here is logical pixels, as sh_wm.c's.
 * Markers: "wm: snap", "wm: unsnap", "wm: tile", "wm: tabs", "wm: tab". */
#include "sh.h"

#define TITLE_LH 40           /* sh_wm.c's title bar, logical */
#define MAGNET   12           /* how near an edge clings */
#define EDGE     6            /* how near a monitor's edge a drag docks */
#define DWELL    300          /* ms the pointer stays at an edge between two monitors before it docks there */
#define CORNER   120          /* how far along an edge a corner reaches */
#define TILE_GAP 8
#define TAB_GAP  4
#define TAB_MAXW 220
#define TG_MAX   8
#define TG_TABS  10
#define SN_MAX   32
#define TL_OUTS  8
#define TABS_FILE "/tmp/.dv-shell-tabs"
#define AUTO_FILE "/var/lib/devios/shell-tiling"
#define OUTS_CONF "/etc/devios/outputs.conf"
#define COMP_OUT_LIST 64      /* more monitors than dv-compositor ever sends: no flags word looked for */

enum { Z_NONE, Z_LEFT, Z_RIGHT, Z_TL, Z_TR, Z_BL, Z_BR, Z_MAX, Z_TILE };
static const char *const zname[] = { "none", "left", "right", "top-left", "top-right", "bottom-left", "bottom-right", "max", "tile" };

static uint32_t t_rd32(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }
static int iabs(int v) { return v < 0 ? -v : v; }

static void frame_rect(const struct sh_win *w, struct ui_rect *r) { r->x = w->x; r->y = w->y; r->w = w->cw; r->h = w->top + w->ch; }

/* a window that docks and tiles: one that may be resized, no dialog, not fullscreen */
static int tile_ok(const struct sh_win *w)
{
    return w && (w->flags & UI_WIN_RESIZABLE) && !(w->flags & (UI_WIN_DIALOG | UI_WIN_FULLSCREEN)) && !(w->state & SH_WIN_GHOST);
}

/* a window that may be a tab: also one of ours with our title bar, no owner, with a task button */
static int tab_ok(const struct sh_win *w)
{
    return tile_ok(w) && !(w->flags & (UI_WIN_NO_FRAME | UI_WIN_NO_TASKBAR)) && !w->owner;
}

/* ------------------------------------------------------------------ the monitors */
static int outs_raw[TL_OUTS][8];       /* screen pixels as they came: x, y, w, h, then the work area's */
static int nouts;

struct tl_out { int x, y, w, h, wx, wy, ww, wh; };

static void outs_changed_from(int nw[][8], int k);
static int outs_real;                  /* the list came from dv-compositor (SHE_OUTPUTS) */
static uint32_t outs_flags, outs_gen;  /* multimon-taskbar: the word after the list (SH_OUTS_TASKBARS); a count of the changes */
static int seen_beyond;                /* no list: a pointer or a window was seen right of or below the shell's screen */
static const char *outs_from = "dv-compositor";

void tile_ev_outputs(const uint8_t *p, uint32_t len)
{
    outs_real = 1;
    outs_from = "dv-compositor";
    uint32_t n = len >= 4 ? t_rd32(p) : 0, fl = 0;
    if (n <= COMP_OUT_LIST && len >= 4 + n * 32 + 4) fl = t_rd32(p + 4 + n * 32);   /* an older dv-compositor: no word */
    if (fl != outs_flags) { outs_flags = fl; outs_gen++; }
    if (n > TL_OUTS) n = TL_OUTS;
    if (len < 4 + n * 32) return;
    int nw[TL_OUTS][8], k = 0;
    for (uint32_t i = 0; i < n; i++) {
        int v[8];
        for (int j = 0; j < 8; j++) v[j] = (int)t_rd32(p + 4 + i * 32 + j * 4);
        if (v[2] <= 0 || v[3] <= 0 || v[6] <= 0 || v[7] <= 0) continue;
        memcpy(nw[k++], v, sizeof v);
    }
    if (k == nouts && !memcmp(nw, outs_raw, sizeof nw[0] * (size_t)k)) return;   /* the same again (a hello) */
    outs_changed_from(nw, k);
}

static int out_count(void) { return nouts ? nouts : 1; }

static void out_get(int i, struct tl_out *o)
{
    if (!nouts || i < 0 || i >= nouts) {
        o->x = o->y = o->wx = o->wy = 0;
        o->w = o->ww = sh_scr_w;
        o->h = sh_scr_h;
        o->wh = sh_work_h;
        return;
    }
    const int *v = outs_raw[i];
    o->x = gfx_lx(v[0]); o->y = gfx_lx(v[1]);
    o->w = gfx_lx(v[0] + v[2]) - o->x; o->h = gfx_lx(v[1] + v[3]) - o->y;
    o->wx = gfx_lx(v[4]); o->wy = gfx_lx(v[5]);
    o->ww = gfx_lx(v[4] + v[6]) - o->wx; o->wh = gfx_lx(v[5] + v[7]) - o->wy;
    if (i == 0 && o->wy + o->wh > sh_work_h && o->y == 0) o->wh = sh_work_h - o->wy;   /* the primary: the shell's own taskbar line */
}

static int out_at(int x, int y)
{
    for (int i = 0; i < out_count(); i++) {
        struct tl_out o;
        out_get(i, &o);
        if (x >= o.x && y >= o.y && x < o.x + o.w && y < o.y + o.h) return i;
    }
    return -1;
}

static int out_near(int x, int y)
{
    int best = 0;
    long bd = -1;
    for (int i = 0; i < out_count(); i++) {
        struct tl_out o;
        out_get(i, &o);
        long dx = x < o.x ? o.x - x : x >= o.x + o.w ? x - (o.x + o.w - 1) : 0;
        long dy = y < o.y ? o.y - y : y >= o.y + o.h ? y - (o.y + o.h - 1) : 0;
        long d = dx * dx + dy * dy;
        if (bd < 0 || d < bd) { bd = d; best = i; }
    }
    return best;
}

static int out_of_rect(const struct ui_rect *r) { return out_near(r->x + r->w / 2, r->y + r->h / 2); }
static int out_of(const struct sh_win *w) { struct ui_rect r; frame_rect(w, &r); return out_of_rect(&r); }

/* ------------------------------------------------------------------ outputs.conf, for an older dv-compositor */
static int conf_word(const char *w, int n, const char *k)
{
    int i = 0;
    for (; i < n && k[i]; i++) if (w[i] != k[i]) return 0;
    return i == n && !k[i];
}

static const char *conf_num(const char *s, const char *e, int *v, int neg)
{
    int m = 0, n = 0, any = 0;
    if (neg && s < e && *s == '-') { m = 1; s++; }
    while (s < e && *s >= '0' && *s <= '9') { if (n < 100000) n = n * 10 + (*s - '0'); s++; any = 1; }
    if (!any) return 0;
    *v = m ? -n : n;
    return s;
}

/* one line as comp_out.c's one_line: NAME WxH+X+Y [fb|dev|fake] [primary] [hz=N] [mm=WxH]; 1 an empty line, -1 wrong */
static int conf_line(const char *s, int n, int *v, int *kind, int *prim)
{
    int i = 0, field = 0;
    *kind = 2; *prim = 0;                          /* 0 fb, 1 dev, 2 fake (dv-compositor's default) */
    while (i < n) {
        while (i < n && (s[i] == ' ' || s[i] == '\t' || s[i] == '\r')) i++;
        int b = i;
        while (i < n && s[i] != ' ' && s[i] != '\t' && s[i] != '\r') i++;
        int len = i - b;
        if (!len) break;
        const char *w = s + b, *e = w + len, *q;
        if (field == 1) {
            if (!(q = conf_num(w, e, &v[2], 0)) || q >= e || *q != 'x' || !(q = conf_num(q + 1, e, &v[3], 0)) || q >= e ||
                *q != '+' || !(q = conf_num(q + 1, e, &v[0], 1)) || q >= e || *q != '+' || !(q = conf_num(q + 1, e, &v[1], 1)) ||
                q != e || v[2] < 320 || v[3] < 200 || v[2] > 8192 || v[3] > 8192) return -1;
        } else if (field > 1) {
            if (conf_word(w, len, "primary")) *prim = 1;
            else if (conf_word(w, len, "fb")) *kind = 0;
            else if (conf_word(w, len, "dev")) *kind = 1;
            else if (conf_word(w, len, "fake")) *kind = 2;
            else if (len < 3 || (memcmp(w, "hz=", 3) && memcmp(w, "mm=", 3))) return -1;   /* dv-compositor refuses the file */
        }
        field++;
    }
    return field == 0 ? 1 : field < 2 ? -1 : 0;
}

/* the monitors from outputs.conf (screen pixels, the primary first), as dv-compositor lays them out; 0 when the file is
 * not there or not one dv-compositor would take, or its primary is not the shell's screen (then it runs one screen) */
static int conf_outs(int nw[][8])
{
    void *d = 0;
    size_t n = 0;
    if (!vfs_read_all("/proc/cmdline", &d, &n, 4096) && d) {     /* comp.outputs= on the command line wins over the file */
        int on = 0;
        for (size_t i = 0; i + 13 <= n; i++) if (!memcmp((char *)d + i, "comp.outputs=", 13)) on = 1;
        kmfree(d);
        if (on) return 0;
    }
    d = 0; n = 0;
    if (vfs_read_all(OUTS_CONF, &d, &n, 16384) || !d) return 0;
    int t[TL_OUTS][8], kind[TL_OUTS], prim[TL_OUTS], k = 0, bad = 0;
    const char *s = d, *end = s + n;
    while (s < end && !bad) {
        const char *b = s;
        while (s < end && *s != '\n' && *s != '#') s++;
        int len = (int)(s - b);
        while (s < end && *s != '\n') s++;
        if (s < end) s++;
        if (k == TL_OUTS) { bad = 1; break; }
        int r = conf_line(b, len, t[k], &kind[k], &prim[k]);
        if (r < 0) bad = 1;
        else if (r == 0) k++;
    }
    kmfree(d);
    if (bad || k < 2) return 0;
    int nfb = 0, ndev = 0, np = 0, p = -1;
    for (int i = 0; i < k; i++) {
        nfb += kind[i] == 0; ndev += kind[i] == 1; np += prim[i];
        if (prim[i]) p = i;
        for (int j = 0; j < i; j++)
            if (t[i][0] < t[j][0] + t[j][2] && t[j][0] < t[i][0] + t[i][2] && t[i][1] < t[j][1] + t[j][3] && t[j][1] < t[i][1] + t[i][3])
                return 0;                                         /* two overlap */
    }
    if (np > 1 || nfb > 1 || (!nfb && !ndev)) return 0;
    if (p < 0) {                                                  /* the fb output, else the first dev one */
        for (int i = k - 1; i >= 0; i--) if (kind[i] == 1) p = i;
        for (int i = 0; i < k; i++) if (kind[i] == 0) p = i;
    }
    int x0 = t[0][0], y0 = t[0][1];
    for (int i = 0; i < k; i++) { if (t[i][0] < x0) x0 = t[i][0]; if (t[i][1] < y0) y0 = t[i][1]; }
    int m = 0;
    for (int pass = 0; pass < 2; pass++)
        for (int i = 0; i < k; i++) {
            if ((pass == 0) != (i == p)) continue;
            int *v = nw[m++];
            v[0] = v[4] = t[i][0] - x0; v[1] = v[5] = t[i][1] - y0;
            v[2] = v[6] = t[i][2]; v[3] = v[7] = t[i][3];
        }
    /* its primary has to be the shell's screen at 0,0, else dv-compositor did not take this layout */
    if (nw[0][0] || nw[0][1] || gfx_lx(nw[0][2]) != sh_scr_w || gfx_lx(nw[0][3]) != sh_scr_h) return 0;
    nw[0][7] = gfx_px(sh_work_h);                                 /* the taskbar's line, as dv-compositor's work area */
    return m;
}

int tile_conf_outs_for_test(int nw[][8]) { return conf_outs(nw); }   /* a real outputs.conf */

/* no SHE_OUTPUTS yet: outputs.conf, read again when the shell's screen or the file changes (looked at every 5 s at most) */
static void outs_ensure(void)
{
    static int cw = -1, ch = -1;
    static int64_t cm = -2;
    static uint64_t ct;
    if (outs_real || sh_scr_w <= 0) return;
    uint64_t now = wm_now();
    if (cw == sh_scr_w && ch == sh_scr_h && ct && now - ct < 5000) return;
    ct = now ? now : 1;
    struct vfs_stat st;
    int64_t mt = vfs_stat(OUTS_CONF, &st) ? -1 : st.mtime;
    if (cw == sh_scr_w && ch == sh_scr_h && mt == cm) return;
    cw = sh_scr_w; ch = sh_scr_h; cm = mt;
    int nw[TL_OUTS][8];
    int k = conf_outs(nw);
    outs_from = "outputs.conf: dv-compositor sends none";
    if (k == nouts && (!k || !memcmp(nw, outs_raw, sizeof nw[0] * (size_t)k))) return;
    outs_changed_from(nw, k);
}

/* the shell's own screen is the one monitor known: is there one right of or below it (a pointer or a window was there)? */
static int beyond(int x, int y)
{
    if (nouts) return 0;
    if (!seen_beyond)
        for (int i = 0; i < sh_nwins; i++) {
            const struct sh_win *w = &sh_wins[i];
            if (w->x + w->cw / 2 >= sh_scr_w || w->y + (w->top + w->ch) / 2 >= sh_scr_h) seen_beyond = 1;
        }
    return seen_beyond && (x >= sh_scr_w || y >= sh_scr_h);
}

/* the monitor beside oi in direction dir (-1 left, 1 right), or -1 */
static int out_beside(int oi, int dir)
{
    struct tl_out o;
    out_get(oi, &o);
    int best = -1, bd = 0, cy = o.y + o.h / 2;
    for (int i = 0; i < out_count(); i++) {
        if (i == oi) continue;
        struct tl_out q;
        out_get(i, &q);
        int qc = q.x + q.w / 2, oc = o.x + o.w / 2;
        if (dir < 0 ? qc >= oc : qc <= oc) continue;
        int d = iabs(qc - oc) + iabs(q.y + q.h / 2 - cy) * 2;
        if (best < 0 || d < bd) { best = i; bd = d; }
    }
    return best;
}

static void zone_rect(int z, int oi, struct ui_rect *r)
{
    struct tl_out o;
    out_get(oi, &o);
    int hw = o.ww / 2, hh = o.wh / 2;
    switch (z) {
    case Z_LEFT:  *r = (struct ui_rect){ o.wx, o.wy, hw, o.wh }; break;
    case Z_RIGHT: *r = (struct ui_rect){ o.wx + hw, o.wy, o.ww - hw, o.wh }; break;
    case Z_TL:    *r = (struct ui_rect){ o.wx, o.wy, hw, hh }; break;
    case Z_TR:    *r = (struct ui_rect){ o.wx + hw, o.wy, o.ww - hw, hh }; break;
    case Z_BL:    *r = (struct ui_rect){ o.wx, o.wy + hh, hw, o.wh - hh }; break;
    case Z_BR:    *r = (struct ui_rect){ o.wx + hw, o.wy + hh, o.ww - hw, o.wh - hh }; break;
    default:      *r = (struct ui_rect){ o.wx, o.wy, o.ww, o.wh }; break;
    }
}

/* a maximised window's own size is the compositor's (the shell never sees it): two thirds of the monitor, in its middle */
static void default_rect(int oi, struct ui_rect *r)
{
    struct tl_out o;
    out_get(oi, &o);
    r->w = o.ww * 2 / 3; r->h = o.wh * 2 / 3;
    r->x = o.wx + (o.ww - r->w) / 2; r->y = o.wy + (o.wh - r->h) / 2;
}

/* r onto monitor oi (when it is not on it): at the same place in proportion, no larger than the work area there */
static void onto(int oi, struct ui_rect *r)
{
    struct tl_out b;
    out_get(oi, &b);
    int from = out_at(r->x + r->w / 2, r->y + r->h / 2);
    if (r->w > b.ww) r->w = b.ww;
    if (r->h > b.wh) r->h = b.wh;
    if (from < 0) { r->x = b.wx + (b.ww - r->w) / 2; r->y = b.wy + (b.wh - r->h) / 2; return; }   /* on no monitor */
    if (from != oi) {
        struct tl_out a;
        out_get(from, &a);
        long fx = a.ww > r->w ? (long)(r->x - a.wx) * 1000 / (a.ww - r->w) : 500;
        long fy = a.wh > r->h ? (long)(r->y - a.wy) * 1000 / (a.wh - r->h) : 500;
        if (fx < 0) fx = 0;
        if (fx > 1000) fx = 1000;
        if (fy < 0) fy = 0;
        if (fy > 1000) fy = 1000;
        r->x = b.wx + (int)((b.ww - r->w) * fx / 1000);
        r->y = b.wy + (int)((b.wh - r->h) * fy / 1000);
    }
    if (r->x < b.wx) r->x = b.wx;
    if (r->y < b.wy) r->y = b.wy;
    if (r->x + r->w > b.wx + b.ww) r->x = b.wx + b.ww - r->w;
    if (r->y + r->h > b.wy + b.wh) r->y = b.wy + b.wh - r->h;
}

/* sh_wm.c: the work area of the monitor under the pointer (a title bar dragged stays on it) */
void tile_work_at(int sx, int sy, struct ui_rect *r)
{
    outs_ensure();
    int oi = out_at(sx, sy);
    if (oi < 0) oi = out_near(sx, sy);
    struct tl_out o;
    out_get(oi, &o);
    r->x = o.wx; r->y = o.wy; r->w = o.ww; r->h = o.wh;
}

/* multimon-taskbar (sh_taskbar.c): the monitors as dv-compositor said them (the primary first), whether it keeps room for a taskbar
 * at the foot of each (SH_OUTS_TASKBARS), a monitor's rectangle and the top of its taskbar (logical), the monitor of a window */
int tile_monitors(void) { return outs_real ? out_count() : 1; }
int tile_taskbars_ok(void) { return outs_real && nouts > 1 && (outs_flags & SH_OUTS_TASKBARS); }
uint32_t tile_outs_gen(void) { return outs_gen; }
void tile_monitor(int i, struct ui_rect *r, int *tb_top)
{
    struct tl_out o;
    out_get(i, &o);
    r->x = o.x; r->y = o.y; r->w = o.w; r->h = o.h;
    if (i <= 0 || i >= nouts) { *tb_top = sh_work_h; return; }      /* the primary: the shell's own screen */
    *tb_top = gfx_lx(outs_raw[i][1] + outs_raw[i][3] - UI_TB_H * gfx_draw_pct / 100);   /* as dv_shell.c's sh_work_h */
}
int tile_monitor_of(const struct sh_win *w) { return out_of(w); }

/* "Monitor 2": numbered from the left (then from the top), as they stand */
static int out_number(int oi)
{
    struct tl_out o;
    out_get(oi, &o);
    int n = 1;
    for (int i = 0; i < out_count(); i++) {
        struct tl_out q;
        out_get(i, &q);
        if (i != oi && (q.x < o.x || (q.x == o.x && q.y < o.y))) n++;
    }
    return n;
}

/* ------------------------------------------------------------------ docked windows */
struct snap { uint32_t win; int zone, out; struct ui_rect restore, set; };
static struct snap snaps[SN_MAX];

static struct snap *snap_of(uint32_t win)
{
    for (int i = 0; i < SN_MAX; i++) if (win && snaps[i].win == win) return &snaps[i];
    return 0;
}

static struct snap *snap_new(uint32_t win)
{
    struct snap *s = snap_of(win);
    for (int i = 0; i < SN_MAX && !s; i++) if (!snaps[i].win) s = &snaps[i];
    if (s) { memset(s, 0, sizeof *s); s->win = win; }
    return s;
}

static void snap_drop(uint32_t win) { struct snap *s = snap_of(win); if (s) memset(s, 0, sizeof *s); }

/* the place it was docked to, while it is still there (a move by hand ends it; a maximised one is not docked now) */
static int zone_now(const struct sh_win *w)
{
    struct snap *s = w ? snap_of(w->id) : 0;
    if (!s || (w->state & SH_WIN_MAX)) return Z_NONE;
    return iabs(w->x - s->set.x) <= 2 && iabs(w->y - s->set.y) <= 2 ? s->zone : Z_NONE;
}

static void geom(uint32_t win, const struct ui_rect *r) { sh_wop(win, SH_WOP_GEOM, r->x, r->y, r->w, r->h); }

static void place_snapped(struct sh_win *w, int z, int oi, const struct ui_rect *r, const struct ui_rect *restore)
{
    struct snap *s = snap_of(w->id);
    struct ui_rect rs;
    if (restore) rs = *restore;
    else if (s && zone_now(w)) rs = s->restore;
    else if (w->state & SH_WIN_MAX) default_rect(oi, &rs);
    else frame_rect(w, &rs);
    if (!(s = snap_new(w->id))) return;
    s->zone = z; s->out = oi; s->restore = rs; s->set = *r;
    geom(w->id, r);
}

static void snap_to(struct sh_win *w, int z, int oi, const struct ui_rect *restore)
{
    if (!tile_ok(w)) return;
    struct ui_rect r;
    zone_rect(z, oi, &r);
    place_snapped(w, z, oi, &r, restore);
    sh_wop(w->id, SH_WOP_LOG, 0, 0, 0, 0);
    ui_mk("wm: snap \"%s\" %s", sh_log_title(w), zname[z]);
}

/* back to the size it had before it was docked, on the monitor it is on now */
static void unsnap(struct sh_win *w)
{
    struct snap *s = snap_of(w->id);
    if (!s) return;
    struct ui_rect r = s->restore;
    onto(out_of(w), &r);
    snap_drop(w->id);
    geom(w->id, &r);
    sh_wop(w->id, SH_WOP_LOG, 0, 0, 0, 0);
    ui_mk("wm: unsnap \"%s\"", sh_log_title(w));
}

static int tile_out(int oi);
static int auto_on;
static uint64_t sigs[TL_OUTS];
static void auto_check(void);

/* the monitors changed (another size, one more, one taken away): the docked windows take their places again on the
 * monitor they were on, found by its corner, else by its place in the list when there are as many as before (the ones
 * right of a larger one move along), else the one nearest to where it was; tiled ones are tiled again.  dv-compositor
 * may have moved a window whose monitor went (wm_relayout) before this comes: one of the size it was docked at counts */
static void outs_changed_from(int nw[][8], int k)
{
    struct { uint32_t win; int zone, out, raw[4]; } was[SN_MAX];
    int nwas = 0, first = !nouts, was_n = nouts;
    for (int i = 0; i < SN_MAX && !first; i++) {
        struct snap *s = &snaps[i];
        struct sh_win *w = s->win ? wm_shwin(s->win) : 0;
        if (!w || s->out < 0 || s->out >= nouts) continue;
        struct ui_rect f;
        frame_rect(w, &f);
        int z = zone_now(w);
        if (!z && !(w->state & SH_WIN_MAX) && iabs(f.w - s->set.w) <= 2 && iabs(f.h - s->set.h) <= 2) z = s->zone;
        if (!z) continue;
        was[nwas].win = s->win; was[nwas].zone = z; was[nwas].out = s->out;
        memcpy(was[nwas].raw, outs_raw[s->out], sizeof was[nwas].raw);
        nwas++;
    }
    memcpy(outs_raw, nw, sizeof nw[0] * (size_t)k);
    nouts = k;
    outs_gen++;
    ui_mk("wm: monitors %d (%s)", k, outs_from);
    if (first) return;
    int retile[TL_OUTS];
    memset(retile, 0, sizeof retile);
    for (int i = 0; i < nwas; i++) {
        struct sh_win *w = wm_shwin(was[i].win);
        struct snap *s = snap_of(was[i].win);
        if (!w || !s) continue;
        int oi = -1;
        for (int j = 0; j < nouts; j++) if (outs_raw[j][0] == was[i].raw[0] && outs_raw[j][1] == was[i].raw[1]) oi = j;
        if (oi < 0 && nouts == was_n) oi = was[i].out;
        if (oi < 0) oi = out_near(gfx_lx(was[i].raw[0] + was[i].raw[2] / 2), gfx_lx(was[i].raw[1] + was[i].raw[3] / 2));
        if (was[i].zone == Z_TILE) { retile[oi] = 1; continue; }
        struct ui_rect r, rs = s->restore;
        zone_rect(was[i].zone, oi, &r);
        onto(oi, &rs);
        place_snapped(w, was[i].zone, oi, &r, &rs);
        ui_mk("wm: snap \"%s\" %s (the monitors changed)", sh_log_title(w), zname[was[i].zone]);
    }
    memset(sigs, 0, sizeof sigs);
    if (auto_on) auto_check();
    else for (int j = 0; j < nouts; j++) if (retile[j]) tile_out(j);
}

/* ------------------------------------------------------------------ tab groups */
struct tgrp { int used, n, act, max; uint32_t key; uint32_t win[TG_TABS]; struct ui_rect r; uint64_t settle; };
static struct tgrp grps[TG_MAX];
static uint32_t tg_rev = 1, tg_keys;
static uint32_t hov_win;
static int hov_tab = -1, hov_close;

static struct tgrp *grp_of(uint32_t win, int *idx)
{
    for (int g = 0; g < TG_MAX; g++) {
        if (!grps[g].used) continue;
        for (int i = 0; i < grps[g].n; i++)
            if (grps[g].win[i] == win) { if (idx) *idx = i; return &grps[g]; }
    }
    return 0;
}

static struct tgrp *grp_new(void)
{
    for (int g = 0; g < TG_MAX; g++)
        if (!grps[g].used) {
            memset(&grps[g], 0, sizeof grps[g]);
            grps[g].used = 1;
            grps[g].key = 0x80000000u | ++tg_keys;
            return &grps[g];
        }
    return 0;
}

int tile_tabs(uint32_t win) { struct tgrp *t = grp_of(win, 0); return t ? t->n : 0; }
uint32_t tile_tab_rev(uint32_t win) { return grp_of(win, 0) ? tg_rev : 0; }

static void grp_redraw(struct tgrp *t)
{
    tg_rev++;
    for (int i = 0; t && i < t->n; i++) wm_frame_redraw(t->win[i]);
}

static void grp_save(void)
{
    char b[1024];
    int n = 0;
    for (int g = 0; g < TG_MAX; g++) {
        struct tgrp *t = &grps[g];
        if (!t->used || t->n < 2) continue;
        n += ksnprintf(b + n, sizeof b - (size_t)n, "g %d", t->act);
        for (int i = 0; i < t->n; i++) n += ksnprintf(b + n, sizeof b - (size_t)n, " %x", t->win[i]);
        n += ksnprintf(b + n, sizeof b - (size_t)n, "\n");
        if (n >= (int)sizeof b - 120) break;
    }
    vfs_write_all(TABS_FILE, b, (size_t)n);
}

/* a dv-shell that starts again: the groups of the windows that are still there */
static void grp_load(void)
{
    void *d = 0;
    size_t n = 0;
    if (vfs_read_all(TABS_FILE, &d, &n, 8192) || !d) return;
    int ng = 0;
    for (char *l = d; l && *l; ) {
        char *e = strchr(l, '\n');
        if (e) *e = 0;
        if (l[0] == 'g' && l[1] == ' ') {
            struct tgrp *t = grp_new();
            char *q = l + 2;
            int act = (int)kstrtol(q, &q, 10);
            while (t && *q && t->n < TG_TABS) {
                uint32_t id = (uint32_t)kstrtoul(q, &q, 16);
                if (!id) break;
                struct sh_win *w = wm_shwin(id);
                if (w && tab_ok(w) && !grp_of(id, 0)) t->win[t->n++] = id;
                else if (act >= t->n && act > 0) act--;
            }
            if (t && t->n >= 2) {
                t->act = act >= 0 && act < t->n ? act : 0;
                struct sh_win *a = wm_shwin(t->win[t->act]);
                if (a) { frame_rect(a, &t->r); t->max = (a->state & SH_WIN_MAX) != 0; }
                t->settle = wm_now() + 1500;
                ng++;
            } else if (t) {
                for (int i = 0; i < t->n; i++) sh_wop(t->win[i], SH_WOP_TABHIDE, 0, 0, 0, 0);   /* nothing left hidden */
                memset(t, 0, sizeof *t);
            }
        }
        l = e ? e + 1 : 0;
    }
    kmfree(d);
    if (ng) { ui_mk("wm: tabs: %d group%s found again", ng, ng == 1 ? "" : "s"); tg_rev++; }
}

/* member k shows in the group's place (raised, focused); hide (when not 0) goes behind it */
static void grp_show(struct tgrp *t, int k, uint32_t hide)
{
    uint32_t id = t->win[k];
    struct snap *hs = hide ? snap_of(hide) : 0;
    geom(id, &t->r);
    if (t->max) sh_wop(id, SH_WOP_MAX, 1, 0, 0, 0);
    sh_wop(id, SH_WOP_TABHIDE, 0, 0, 0, 0);
    if (hide && hide != id) sh_wop(hide, SH_WOP_TABHIDE, 1, 0, 0, 0);
    if (hs) {                                         /* docked as the one before it */
        struct snap c = *hs;
        struct snap *s = snap_new(id);
        if (s) { *s = c; s->win = id; }
        snap_drop(hide);
    }
    t->act = k;
    t->settle = wm_now() + 700;
}

static void tab_switch(struct tgrp *t, int k)
{
    if (!t || k < 0 || k >= t->n || k == t->act) return;
    struct sh_win *w = wm_shwin(t->win[k]);
    grp_show(t, k, t->win[t->act]);
    if (w) ui_mk("wm: tab \"%s\"", sh_log_title(w));
    grp_redraw(t);
    grp_save();
}

/* win (and the tabs it has) becomes a tab of target's window, shown in its place; 0, or -1 when it can't */
int tile_tab_join(uint32_t win, uint32_t target)
{
    struct sh_win *w = wm_shwin(win), *tw = wm_shwin(target);
    if (!w || !tw || win == target || !tab_ok(w) || !tab_ok(tw)) return -1;
    struct tgrp *src = grp_of(win, 0), *t = grp_of(target, 0);
    if (src && src == t) return -1;
    uint32_t add[TG_TABS];
    int na = 0;
    add[na++] = win;
    for (int i = 0; src && i < src->n; i++) if (src->win[i] != win) add[na++] = src->win[i];
    if ((t ? t->n : 1) + na > TG_TABS) {
        ui_notify("Too many tabs", "A window can hold ten tabs at most.", 0);
        return -1;
    }
    if (src) memset(src, 0, sizeof *src);
    if (!t) {
        if (!(t = grp_new())) return -1;
        t->win[0] = target;
        t->n = 1;
        t->act = 0;
        if (!(tw->state & SH_WIN_MAX)) frame_rect(tw, &t->r);
        else default_rect(out_of(tw), &t->r);
        t->max = (tw->state & SH_WIN_MAX) != 0;
    }
    uint32_t was = t->win[t->act];
    int at = t->act + 1;
    memmove(&t->win[at + na], &t->win[at], sizeof t->win[0] * (size_t)(t->n - at));
    memcpy(&t->win[at], add, sizeof add[0] * (size_t)na);
    t->n += na;
    snap_drop(win);
    grp_show(t, at, was);
    ui_mk("wm: tabs \"%s\" joins \"%s\" (%d tabs)", sh_log_title(w), sh_log_title(tw), t->n);
    grp_redraw(t);
    for (int i = 0; i < na; i++) wm_frame_redraw(add[i]);
    grp_save();
    return 0;
}

/* win is a window of its own again: aside = 1 a little down and right of the group (the menu), 0 where it is (a drag
 * goes on with it) */
void tile_tab_detach(uint32_t win, int aside)
{
    int k;
    struct tgrp *t = grp_of(win, &k);
    struct sh_win *w = wm_shwin(win);
    if (!t || !w) return;
    int was_act = k == t->act;
    struct ui_rect r = t->r;
    memmove(&t->win[k], &t->win[k + 1], sizeof t->win[0] * (size_t)(t->n - k - 1));
    t->n--;
    if (t->act > k) t->act--;
    if (was_act && t->n) grp_show(t, k < t->n ? k : t->n - 1, 0);
    if (aside || !was_act) {
        r.x += 40; r.y += 40;
        geom(win, &r);
        sh_wop(win, SH_WOP_TABHIDE, 0, 0, 0, 0);      /* shown (when it was a tab behind), raised and focused */
    } else sh_wop(win, SH_WOP_FOCUS, 0, 0, 0, 0);     /* above the one that shows in the group's place now */
    snap_drop(win);
    ui_mk("wm: tab out \"%s\"", sh_log_title(w));
    if (t->n < 2) {                                   /* one window is no group */
        uint32_t last = t->n ? t->win[0] : 0;
        memset(t, 0, sizeof *t);
        if (last) wm_frame_redraw(last);
    } else grp_redraw(t);
    tg_rev++;
    wm_frame_redraw(win);
    grp_save();
}

/* ---- the tab bar in a title bar (sh_wm.c draws the rest); bw: the width of its buttons */
static int tabs_geo(const struct sh_win *w, int n, int bw, int *x0, int *tw)
{
    int avail = w->cw - 16 - bw - 8;
    int t = (avail - (n - 1) * TAB_GAP) / (n ? n : 1);
    if (t > TAB_MAXW) t = TAB_MAXW;
    if (t < 36) t = 36;
    *x0 = 8;
    *tw = t;
    return avail > 0;
}

static int tab_close_shown(int tw, int on, int hot) { return (on || hot) && tw >= 72; }

void tile_tabs_paint(ui_gc *g, const struct sh_win *w, int bw, int active, ui_color tc)
{
    struct tgrp *t = grp_of(w->id, 0);
    int x0, tw;
    if (!t || t->n < 2 || !tabs_geo(w, t->n, bw, &x0, &tw)) return;
    const struct font *fn = ui_font(UI_FONT_BODY), *fb = ui_font(UI_FONT_BOLD);
    int y = 5, h = TITLE_LH - 10;
    for (int i = 0; i < t->n; i++) {
        int x = x0 + i * (tw + TAB_GAP);
        if (x + tw > w->cw - 16 - bw) break;
        const struct sh_win *m = wm_shwin(t->win[i]);
        int on = i == t->act, hot = hov_win == w->id && hov_tab == i;
        ui_color bg = on ? UI_ARGB(active ? 96 : 60, 255, 255, 255) : UI_ARGB(hot ? 48 : 20, 255, 255, 255);
        ui_fill_round(g, x, y, tw, h, 8, bg);
        if (on) ui_frame_round(g, x, y, tw, h, 8, 1, UI_ARGB(active ? 150 : 90, 255, 255, 255));
        int tx = x + 8;
        if (m && tw >= 56) { sh_win_icon(g, m, 16, tx, y + (h - 16) / 2); tx += 22; }
        int cl = tab_close_shown(tw, on, hot) ? 22 : 0;
        const struct font *f = on ? fb : fn;
        struct ui_rect tb = { tx, y + (h - f->line_h) / 2, x + tw - 6 - cl - tx, f->line_h };
        if (m && tb.w > 8) ui_text_box(g, f, tb, m->title, on ? tc : gfx_alpha(tc, 200), UI_TEXT_ELLIPSIS);
        if (cl) {                                     /* the tab's x */
            int cx = x + tw - 6 - 9, cy = y + h / 2;
            int hc = hot && hov_close;
            if (hc) gfx_circle(g, cx * 2, cy * 2, 18, UI_HEX(0xF0506E));
            ui_color xc = hc ? UI_HEX(0x0C2526) : gfx_alpha(tc, 220);
            ui_line(g, cx - 3, cy - 3, cx + 3, cy + 3, xc);
            ui_line(g, cx - 3, cy + 3, cx + 3, cy - 3, xc);
        }
    }
}

/* the tab under (fx, fy) in w's title bar (frame coordinates), -1 none; *close: on its x */
int tile_tab_at(const struct sh_win *w, int bw, int fx, int fy, int *close)
{
    struct tgrp *t = grp_of(w->id, 0);
    int x0, tw;
    if (close) *close = 0;
    if (!t || t->n < 2 || fy < 3 || fy >= TITLE_LH - 3 || !tabs_geo(w, t->n, bw, &x0, &tw)) return -1;
    if (fx < x0) return -1;
    int i = (fx - x0) / (tw + TAB_GAP), x = x0 + i * (tw + TAB_GAP);
    if (i >= t->n || fx >= x + tw || x + tw > w->cw - 16 - bw) return -1;
    int hot = hov_win == w->id && hov_tab == i;
    if (close && tab_close_shown(tw, i == t->act, 1)) {
        int cx = x + tw - 6 - 9;
        *close = fx >= cx - 9 && fx < cx + 9;
    }
    (void)hot;
    return i;
}

void tile_tab_hover(uint32_t win, int tab, int close)
{
    if (tab < 0) { win = 0; close = 0; }
    if (hov_win == win && hov_tab == tab && hov_close == close) return;
    uint32_t old = hov_win;
    hov_win = win; hov_tab = tab; hov_close = close;
    tg_rev++;
    if (old) wm_frame_redraw(old);
    if (win && win != old) wm_frame_redraw(win);
}

/* a press on tab k of w's bar: it shows; the window that shows now (for the drag that may follow) */
uint32_t tile_tab_press(struct sh_win *w, int k, int close)
{
    struct tgrp *t = grp_of(w->id, 0);
    if (!t || k < 0 || k >= t->n) return 0;
    uint32_t id = t->win[k];
    if (close) {
        struct sh_win *m = wm_shwin(id);
        if (m) ui_mk("wm: tab closebox \"%s\"", sh_log_title(m));
        if (k != t->act) tab_switch(t, k);            /* it may ask first ("save?"): seen */
        sh_wop(id, SH_WOP_CLOSE, 0, 0, 0, 0);
        return 0;
    }
    tab_switch(t, k);
    return id;
}

/* a tab dragged along the bar: to the place under fx */
void tile_tab_reorder(struct sh_win *w, uint32_t win, int bw, int fx)
{
    int k;
    struct tgrp *t = grp_of(win, &k);
    int x0, tw;
    if (!t || !w || grp_of(w->id, 0) != t || !tabs_geo(w, t->n, bw, &x0, &tw)) return;
    int to = (fx - x0) / (tw + TAB_GAP);
    if (fx < x0) to = 0;
    if (to >= t->n) to = t->n - 1;
    if (to == k) return;
    uint32_t act = t->win[t->act];
    memmove(&t->win[k], &t->win[k + 1], sizeof t->win[0] * (size_t)(t->n - k - 1));
    memmove(&t->win[to + 1], &t->win[to], sizeof t->win[0] * (size_t)(t->n - 1 - to));
    t->win[to] = win;
    for (int i = 0; i < t->n; i++) if (t->win[i] == act) t->act = i;
    grp_redraw(t);
    grp_save();
}

/* ------------------------------------------------------------------ tiling */
static int auto_loaded, dragging;
static uint32_t order[64];
static int norder;

static uint32_t key_of(uint32_t win) { struct tgrp *t = grp_of(win, 0); return t ? t->key : win; }

static int order_pos(uint32_t key)
{
    for (int i = 0; i < norder; i++) if (order[i] == key) return i;
    if (norder == 64) { memmove(order, order + 1, sizeof order[0] * 63); norder--; }
    order[norder] = key;
    return norder++;
}

static int tileable(const struct sh_win *w)
{
    return tile_ok(w) && !w->owner && !(w->flags & UI_WIN_NO_TASKBAR) && !(w->state & (SH_WIN_MIN | SH_WIN_HIDDEN));
}

/* the windows of monitor oi that tile, in their order */
static int tiles_on(int oi, struct sh_win **ls, int max)
{
    int n = 0, pos[32];
    for (int i = 0; i < sh_nwins && n < max; i++) {
        struct sh_win *w = &sh_wins[i];
        if (!tileable(w) || out_of(w) != oi) continue;
        int p = order_pos(key_of(w->id)), k = n++;
        while (k > 0 && pos[k - 1] > p) { ls[k] = ls[k - 1]; pos[k] = pos[k - 1]; k--; }
        ls[k] = w;
        pos[k] = p;
    }
    return n;
}

/* cell i of cnt across total from start, gaps of TILE_GAP between */
static void span(int i, int cnt, int start, int total, int *a, int *len)
{
    int x0 = start + (int)((long)(total + TILE_GAP) * i / cnt);
    int x1 = start + (int)((long)(total + TILE_GAP) * (i + 1) / cnt) - TILE_GAP;
    *a = x0;
    *len = x1 - x0;
}

static int tile_out(int oi)
{
    struct sh_win *ls[16];
    int n = tiles_on(oi, ls, 16);
    if (!n) return 0;
    struct tl_out o;
    out_get(oi, &o);
    int X = o.wx + TILE_GAP, Y = o.wy + TILE_GAP, W = o.ww - 2 * TILE_GAP, H = o.wh - 2 * TILE_GAP;
    for (int i = 0; i < n; i++) {
        struct ui_rect r;
        if (n == 3) {                                 /* one on the left, two on the right */
            span(i ? 1 : 0, 2, X, W, &r.x, &r.w);
            if (i) span(i - 1, 2, Y, H, &r.y, &r.h);
            else { r.y = Y; r.h = H; }
        } else {
            int cols = 1;
            while (cols * cols < n) cols++;
            if (n == 2) cols = 2;
            int rows = (n + cols - 1) / cols, row = i / cols, in_row = row == rows - 1 ? n - row * cols : cols;
            span(i % cols, in_row, X, W, &r.x, &r.w);
            span(row, rows, Y, H, &r.y, &r.h);
        }
        place_snapped(ls[i], Z_TILE, oi, &r, 0);
    }
    return n;
}

void tile_all(void)
{
    int n = 0;
    for (int i = 0; i < out_count(); i++) n += tile_out(i);
    ui_mk("wm: tile %d window%s", n, n == 1 ? "" : "s");
}

static uint64_t out_sig(int oi)
{
    struct sh_win *ls[16];
    int n = tiles_on(oi, ls, 16);
    uint64_t s = 1469598103934665603ull ^ (uint64_t)n;
    for (int i = 0; i < n; i++) s = (s ^ key_of(ls[i]->id)) * 1099511628211ull;
    return s;
}

static void auto_check(void)
{
    if (!auto_on || dragging) return;
    for (int i = 0; i < out_count() && i < TL_OUTS; i++) {
        uint64_t s = out_sig(i);
        if (s == sigs[i]) continue;
        sigs[i] = s;
        tile_out(i);
    }
}

static void auto_set(int on)
{
    auto_on = on;
    vfs_write_all(AUTO_FILE, on ? "auto=1\n" : "auto=0\n", 7);
    memset(sigs, 0, sizeof sigs);
    ui_mk("wm: keep tiled %s", on ? "on" : "off");
    if (on) auto_check();
}

static void auto_load(void)
{
    void *d = 0;
    size_t n = 0;
    auto_loaded = 1;
    if (vfs_read_all(AUTO_FILE, &d, &n, 256) || !d) return;
    auto_on = strstr(d, "auto=1") != 0;
    kmfree(d);
}

/* ------------------------------------------------------------------ the window list changed (sh_wm.c, after its own) */
void tile_wins(void)
{
    static int loaded;
    if (!loaded && sh_nwins) { loaded = 1; grp_load(); }
    if (!auto_loaded) auto_load();
    outs_ensure();
    uint64_t now = wm_now();
    for (int i = 0; i < SN_MAX; i++) if (snaps[i].win && !wm_shwin(snaps[i].win)) memset(&snaps[i], 0, sizeof snaps[i]);
    if (hov_win && !wm_shwin(hov_win)) { hov_win = 0; hov_tab = -1; }
    for (int g = 0; g < TG_MAX; g++) {
        struct tgrp *t = &grps[g];
        if (!t->used) continue;
        uint32_t act = t->win[t->act];
        int j = 0, gone = 0;
        for (int i = 0; i < t->n; i++) {
            if (wm_shwin(t->win[i])) t->win[j++] = t->win[i];
            else gone = 1;
        }
        t->n = j;
        if (gone) {
            int k = -1;
            for (int i = 0; i < t->n; i++) if (t->win[i] == act) k = i;
            if (k >= 0) t->act = k;
            else if (t->n) {                          /* the one on show closed: the tab beside it shows in its place */
                if (t->act >= t->n) t->act = t->n - 1;
                grp_show(t, t->act, 0);
            }
        }
        if (t->n < 2) {
            uint32_t last = t->n ? t->win[0] : 0;
            memset(t, 0, sizeof *t);
            if (last) wm_frame_redraw(last);
            tg_rev++;
            grp_save();
            continue;
        }
        struct sh_win *a = wm_shwin(t->win[t->act]);
        if (a && !(a->state & (SH_WIN_MIN | SH_WIN_HIDDEN))) {
            if (!(a->state & SH_WIN_MAX)) frame_rect(a, &t->r);
            t->max = (a->state & SH_WIN_MAX) != 0;
        }
        if (now >= t->settle)                         /* a tab behind that got the focus or shows by itself: it is the one */
            for (int i = 0; i < t->n; i++) {
                struct sh_win *m = wm_shwin(t->win[i]);
                if (i == t->act || !m) continue;
                if ((m->state & SH_WIN_FOCUSED) || !(m->state & (SH_WIN_HIDDEN | SH_WIN_MIN))) { tab_switch(t, i); break; }
            }
        if (gone) { grp_redraw(t); grp_save(); }
    }
    auto_check();
}

/* ------------------------------------------------------------------ dragging (sh_wm.c) */
static struct ui_layer *pv;
static struct ui_rect pv_r;
static int pv_kind, dz, dz_out;
static uint32_t dtab;

static void pv_hide(void)
{
    if (pv) wm_layer_free(pv);
    pv = 0;
    pv_kind = 0;
}

static void pv_show(int kind, const struct ui_rect *r, const char *label)
{
    if (pv && pv_kind == kind && !memcmp(&pv_r, r, sizeof *r)) return;
    pv_hide();
    if (r->w < 8 || r->h < 8) return;
    pv = wm_layer_new(LK_TIP, r->x, r->y, r->w, r->h, 1);
    if (!pv) return;
    pv_kind = kind;
    pv_r = *r;
    ui_gc g;
    wm_layer_gc(pv, &g);
    gfx_clear(&g, 0, 0, r->w, r->h, 0);
    ui_color a = ui_cur_theme.accent | 0xFF000000u;
    int rad = kind == 2 ? 10 : 16;
    ui_fill_round(&g, 0, 0, r->w, r->h, rad, gfx_alpha(a, kind == 2 ? 150 : 70));
    ui_frame_round(&g, 0, 0, r->w, r->h, rad, 2, gfx_alpha(a, 230));
    if (label) {
        const struct font *f = ui_font(UI_FONT_BOLD);
        struct ui_rect tb = { 8, (r->h - f->line_h) / 2, r->w - 16, f->line_h };
        ui_text_box(&g, f, tb, label, UI_HEX(0xFFFFFF), UI_ALIGN_CENTER | UI_TEXT_ELLIPSIS);
    }
    pv->radius = rad;
    pv->visible = 1;
    wm_layer_damage(pv);
    struct ui_rect from = *r;
    wm_layer_animate(pv, AN_FADE_IN, wm_anim_ms(120), from, *r, 0, 256, 0);
}

/* the window whose title bar is under the pointer, below the dragged one, that w may become a tab of; 0 none */
static uint32_t title_under(const struct sh_win *w, int sx, int sy)
{
    struct sh_win *top = 0;
    struct tgrp *own = grp_of(w->id, 0);
    for (int i = 0; i < sh_nwins; i++) {
        struct sh_win *o = &sh_wins[i];
        if (o->id == w->id || (o->state & (SH_WIN_MIN | SH_WIN_HIDDEN))) continue;
        if (sx < o->x || sy < o->y || sx >= o->x + o->cw || sy >= o->y + o->top + o->ch) continue;
        if (!top || o->z > top->z) top = o;
    }
    if (!top || !tab_ok(top) || (own && grp_of(top->id, 0) == own)) return 0;
    if (sy - top->y >= TITLE_LH || sx >= top->x + top->cw - 100) return 0;
    return top->id;
}

/* where a drag at sx,sy on monitor oi docks; *shared: that edge joins another monitor (the pointer has to stay) */
static int edge_zone(int oi, int sx, int sy, int *shared)
{
    struct tl_out o;
    out_get(oi, &o);
    int cy = o.wh / 5 < CORNER ? o.wh / 5 : CORNER, cx = o.w / 8 < CORNER ? o.w / 8 : CORNER;
    *shared = 0;
    if (sx <= o.x + EDGE) {
        *shared = out_at(o.x - 1, sy) >= 0;
        return sy < o.wy + cy ? Z_TL : sy >= o.wy + o.wh - cy ? Z_BL : Z_LEFT;
    }
    if (sx >= o.x + o.w - 1 - EDGE) {
        *shared = out_at(o.x + o.w, sy) >= 0 || beyond(o.x + o.w, sy);
        return sy < o.wy + cy ? Z_TR : sy >= o.wy + o.wh - cy ? Z_BR : Z_RIGHT;
    }
    if (sy <= o.y + EDGE) {
        *shared = out_at(sx, o.y - 1) >= 0;
        return sx < o.x + cx ? Z_TL : sx >= o.x + o.w - cx ? Z_TR : Z_MAX;
    }
    return Z_NONE;
}

static int pend_z, pend_out;               /* an edge between monitors the pointer is at, since pend_t */
static uint64_t pend_t;
static uint32_t pend_win;

static void show_zone(int z, int oi)
{
    struct ui_rect r;
    zone_rect(z, oi, &r);
    r.x += 6; r.y += 6; r.w -= 12; r.h -= 12;
    pv_show(1, &r, 0);
    dz = z; dz_out = oi; dtab = 0;
}

/* the main loop (sh_wm_tick): the pointer stayed at an edge between two monitors */
void tile_tick(void)
{
    if (!pend_z || !dragging || (dz == pend_z && dz_out == pend_out) || wm_now() - pend_t < DWELL) return;
    if (!wm_shwin(pend_win)) { pend_z = 0; return; }
    show_zone(pend_z, pend_out);
}

/* the main loop's wait: short while an edge between monitors waits for its moment */
int tile_timeout(int t) { return pend_z && dragging && !(dz == pend_z && dz_out == pend_out) && t > 30 ? 30 : t; }

/* a move goes on: the place it would dock to, or the window it would be a tab of, shows */
void tile_drag(struct sh_win *w, int sx, int sy, int mods)
{
    dragging = 1;
    outs_ensure();
    int oi = out_at(sx, sy), z = Z_NONE, shared = 0;
    if (!nouts && (sx >= sh_scr_w || sy >= sh_scr_h)) seen_beyond = 1;
    /* on no monitor known (one the shell is not told of): no docking there, never to another monitor's edge */
    if (oi >= 0 && !(mods & MOD_SHIFT) && tile_ok(w)) z = edge_zone(oi, sx, sy, &shared);
    if (oi < 0) oi = out_near(sx, sy);
    if (z == Z_MAX && (w->flags & UI_WIN_DIALOG)) z = Z_NONE;
    if (z && shared) {                                /* between two monitors: only once the pointer stays (tile_tick) */
        if (z != pend_z || oi != pend_out || w->id != pend_win) { pend_z = z; pend_out = oi; pend_win = w->id; pend_t = wm_now(); }
        if (dz == z && dz_out == oi) return;
        if (wm_now() - pend_t < DWELL) { pv_hide(); dz = 0; dtab = 0; return; }
    } else pend_z = 0;
    if (z) { show_zone(z, oi); return; }
    uint32_t t = !(mods & MOD_SHIFT) && tab_ok(w) ? title_under(w, sx, sy) : 0;
    if (t) {
        struct sh_win *tw = wm_shwin(t);
        struct ui_rect r = { tw->x + 4, tw->y + 3, tw->cw - 8, TITLE_LH - 6 };
        pv_show(2, &r, "Drop here to add as a tab");
        dz = 0; dtab = t;
        return;
    }
    pv_hide();
    dz = 0; dtab = 0;
}

/* a docked window dragged away gets its own size back under the pointer; 1 when it did: *r0 its own place, *dx the
 * pointer's new distance from its left edge */
int tile_drag_unsnap(struct sh_win *w, int sx, int ny, struct ui_rect *r0, int *dx)
{
    struct snap *s = snap_of(w->id);
    if (!s || !zone_now(w) || (auto_on && s->zone == Z_TILE)) return 0;
    struct ui_rect r = s->restore;
    int ndx = w->cw ? *dx * r.w / w->cw : r.w / 2;
    if (ndx > r.w - 40) ndx = r.w - 40;
    if (ndx < 20) ndx = 20;
    r.x = sx - ndx;
    r.y = ny;
    *r0 = s->restore;
    *dx = ndx;
    snap_drop(w->id);
    geom(w->id, &r);
    ui_mk("wm: unsnap \"%s\" (dragged)", sh_log_title(w));
    return 1;
}

/* a move or resize: the frame's edges cling to the work areas' and the other windows' (edges: what moves, 15 a move) */
static void cling(int *v, int target, int *best)
{
    int d = target - *v;
    if (iabs(d) <= MAGNET && iabs(d) < iabs(*best)) *best = d;
}

void tile_magnet(const struct sh_win *w, int edges, int mods, struct ui_rect *r)
{
    if (mods & MOD_SHIFT) return;
    int bx = MAGNET + 1, by = MAGNET + 1, bw = MAGNET + 1, bh = MAGNET + 1;
    int L = r->x, R = r->x + r->w, T = r->y, B = r->y + r->h;
    struct tgrp *own = grp_of(w->id, 0);
    for (int i = 0; i < out_count(); i++) {
        struct tl_out o;
        out_get(i, &o);
        if (R < o.x - MAGNET || L > o.x + o.w + MAGNET || B < o.y - MAGNET || T > o.y + o.h + MAGNET) continue;
        int xs[2] = { o.wx, o.wx + o.ww }, ys[2] = { o.wy, o.wy + o.wh };
        for (int k = 0; k < 2; k++) {
            if (edges & 1) cling(&L, xs[k], &bx);
            if (edges & 2) cling(&R, xs[k], edges == 15 ? &bx : &bw);
            if (edges & 4) cling(&T, ys[k], &by);
            if (edges & 8) cling(&B, ys[k], edges == 15 ? &by : &bh);
        }
    }
    for (int i = 0; i < sh_nwins; i++) {
        const struct sh_win *o = &sh_wins[i];
        if (o->id == w->id || (o->state & (SH_WIN_MIN | SH_WIN_HIDDEN)) || (o->flags & UI_WIN_FULLSCREEN)) continue;
        if (own && grp_of(o->id, 0) == own) continue;
        int oL = o->x, oR = o->x + o->cw, oT = o->y, oB = o->y + o->top + o->ch;
        int vert = T < oB + MAGNET && B > oT - MAGNET, horz = L < oR + MAGNET && R > oL - MAGNET;
        if (vert) {                                   /* side by side: an edge on the other's, or level with it */
            int xs[2] = { oL, oR };
            for (int k = 0; k < 2; k++) {
                if (edges & 1) cling(&L, xs[k], &bx);
                if (edges & 2) cling(&R, xs[k], edges == 15 ? &bx : &bw);
            }
        }
        if (horz) {
            int ys[2] = { oT, oB };
            for (int k = 0; k < 2; k++) {
                if (edges & 4) cling(&T, ys[k], &by);
                if (edges & 8) cling(&B, ys[k], edges == 15 ? &by : &bh);
            }
        }
    }
    if (edges == 15) {                                /* a move: the whole frame */
        if (iabs(bx) <= MAGNET) r->x += bx;
        if (iabs(by) <= MAGNET) r->y += by;
        return;
    }
    if ((edges & 1) && iabs(bx) <= MAGNET) { r->x += bx; r->w -= bx; }
    if ((edges & 2) && iabs(bw) <= MAGNET) r->w += bw;
    if ((edges & 4) && iabs(by) <= MAGNET) { r->y += by; r->h -= by; }
    if ((edges & 8) && iabs(bh) <= MAGNET) r->h += bh;
}

/* the move ended (the left button is up): 1 when the shell placed the window (docked, a tab, tiled) */
int tile_drop(struct sh_win *w, const struct ui_rect *r0, int sx, int sy)
{
    int z = dz, oi = dz_out;
    uint32_t t = dtab;
    pv_hide();
    dz = 0; dtab = 0; pend_z = 0;
    dragging = 0;
    if (t && !tile_tab_join(w->id, t)) return 1;
    if (z == Z_MAX) {
        ui_mk("wm: snap \"%s\" max", sh_log_title(w));
        snap_drop(w->id);
        if (out_of(w) != oi) { struct ui_rect r; default_rect(oi, &r); geom(w->id, &r); }   /* the compositor maximises on its monitor */
        sh_wop(w->id, SH_WOP_MAX, 1, 0, 0, 0);
        return 1;
    }
    if (z) { snap_to(w, z, oi, r0); return 1; }
    if (auto_on && tileable(w)) {                     /* kept tiled: dropped on another one's place, the two swap */
        int po = out_at(sx, sy);
        for (int i = 0; i < sh_nwins && po >= 0; i++) {
            struct sh_win *o = &sh_wins[i];
            if (o->id == w->id || !tileable(o) || out_of(o) != po) continue;
            if (sx < o->x || sy < o->y || sx >= o->x + o->cw || sy >= o->y + o->top + o->ch) continue;
            int a = order_pos(key_of(w->id)), b = order_pos(key_of(o->id));
            uint32_t k = order[a];
            order[a] = order[b];
            order[b] = k;
            ui_mk("wm: tile swap \"%s\" with \"%s\"", sh_log_title(w), sh_log_title(o));
            break;
        }
        memset(sigs, 0, sizeof sigs);
        auto_check();
        return 1;
    }
    return 0;
}

/* a drag ended some other way (the window went, the scale changed) */
void tile_drag_cancel(void)
{
    pv_hide();
    dz = 0; dtab = 0; pend_z = 0;
    if (dragging) { dragging = 0; auto_check(); }
}

/* to monitor nb as it is: docked to the same place there, maximised there, or at the same place in proportion */
static void move_to_out(struct sh_win *w, int nb)
{
    if (nb < 0 || nb >= out_count() || (w->flags & UI_WIN_FULLSCREEN)) return;
    int z = zone_now(w);
    struct snap *s = snap_of(w->id);
    if (w->state & SH_WIN_MAX) {
        struct ui_rect r;
        default_rect(nb, &r);
        snap_drop(w->id);
        geom(w->id, &r);                              /* GEOM ends the maximising; then the whole of nb */
        sh_wop(w->id, SH_WOP_MAX, 1, 0, 0, 0);
    } else if (z && z != Z_TILE && tile_ok(w)) {
        struct ui_rect rs = s->restore;
        onto(nb, &rs);
        snap_to(w, z, nb, &rs);
    } else {
        struct ui_rect r;
        frame_rect(w, &r);
        onto(nb, &r);
        if (!(z == Z_TILE && auto_on)) snap_drop(w->id);   /* kept tiled: it is tiled again there (auto_check) */
        geom(w->id, &r);
        sh_wop(w->id, SH_WOP_LOG, 0, 0, 0, 0);
    }
    ui_mk("wm: to monitor %d \"%s\"", out_number(nb), sh_log_title(w));
}

/* ------------------------------------------------------------------ keys: 4 Super+Up, 5 Super+Down, 6 Super+Left,
 * 7 Super+Right, 8 Super+PageUp, 9 Super+PageDown, 10 Super+T */
void tile_key(struct sh_win *w, int key)
{
    outs_ensure();
    if (key == 10) { tile_all(); return; }
    if (!w) return;
    if (key == 8 || key == 9) {
        int k;
        struct tgrp *t = grp_of(w->id, &k);
        if (t && t->n > 1) tab_switch(t, (k + (key == 9 ? 1 : t->n - 1)) % t->n);
        return;
    }
    int z = zone_now(w), max = (w->state & SH_WIN_MAX) != 0, oi = out_of(w);
    struct snap *s = snap_of(w->id);
    if (s && z) oi = s->out < out_count() ? s->out : oi;
    if (key == 11 || key == 12) { move_to_out(w, out_beside(oi, key == 11 ? -1 : 1)); return; }   /* Super+Shift+Left/Right */
    if (!tile_ok(w) && key != 5) return;
    switch (key) {
    case 4:                                           /* up: the quarter above, or the whole monitor */
        if (max) { sh_wop(w->id, SH_WOP_MAX, 0, 0, 0, 0); return; }   /* as before: Super+Up again gives the size back */
        if (z == Z_LEFT) snap_to(w, Z_TL, oi, 0);
        else if (z == Z_RIGHT) snap_to(w, Z_TR, oi, 0);
        else if (z == Z_BL) snap_to(w, Z_LEFT, oi, 0);
        else if (z == Z_BR) snap_to(w, Z_RIGHT, oi, 0);
        else sh_wop(w->id, SH_WOP_MAX, 1, 0, 0, 0);
        return;
    case 5:                                           /* down: the quarter below, its own size, or minimised */
        if (max) { sh_wop(w->id, SH_WOP_MAX, 0, 0, 0, 0); return; }
        if (z == Z_LEFT) snap_to(w, Z_BL, oi, 0);
        else if (z == Z_RIGHT) snap_to(w, Z_BR, oi, 0);
        else if (z == Z_TL) snap_to(w, Z_LEFT, oi, 0);
        else if (z == Z_TR) snap_to(w, Z_RIGHT, oi, 0);
        else if (z) unsnap(w);
        else sh_wop(w->id, SH_WOP_MIN, 0, 0, 0, 0);
        return;
    case 6: case 7: {                                 /* left, right: the half, back, on to the next monitor */
        int left = key == 6;
        int same = left ? Z_LEFT : Z_RIGHT, other = left ? Z_RIGHT : Z_LEFT;
        if (z == same) {
            int nb = out_beside(oi, left ? -1 : 1);
            if (nb >= 0) snap_to(w, other, nb, 0);
            return;
        }
        if (z == other || z == Z_TILE) { unsnap(w); return; }
        if (z == (left ? Z_TR : Z_TL)) { snap_to(w, left ? Z_TL : Z_TR, oi, 0); return; }
        if (z == (left ? Z_BR : Z_BL)) { snap_to(w, left ? Z_BL : Z_BR, oi, 0); return; }
        if (z == (left ? Z_TL : Z_TR) || z == (left ? Z_BL : Z_BR)) { snap_to(w, same, oi, 0); return; }
        snap_to(w, same, oi, 0);
        return;
    }
    }
}

/* ------------------------------------------------------------------ the window menu (sh_wm.c) */
#define CM_SNAP0   30       /* 30 + zone - 1 */
#define CM_TILE    12
#define CM_AUTO    13
#define CM_TABOUT  14
#define CM_UNSNAP  15
#define CM_TAB0    40
#define CM_OUT0    50       /* 50 + monitor */
static struct ui_menu_item snap_items[7], tab_items[8], out_items[TL_OUTS];
static char tab_lab[8][80], out_lab[TL_OUTS][32];
static uint32_t tab_ids[8];

int tile_menu_items(const struct sh_win *w, struct ui_menu_item *it, int n)
{
    outs_ensure();
    if (tile_ok(w)) {
        static const char *const sl[6] = { "Left half", "Right half", "Top left", "Top right", "Bottom left", "Bottom right" };
        int z = zone_now(w);
        for (int i = 0; i < 6; i++)
            snap_items[i] = (struct ui_menu_item){ sl[i], CM_SNAP0 + i, 0, 0, z == i + 1 ? UI_MI_CHECKED : 0, 0, 0 };
        it[n++] = (struct ui_menu_item){ "Dock", 0, 0, 0, 0, snap_items, 6 };
        if (z) it[n++] = (struct ui_menu_item){ "Undock", CM_UNSNAP, 0, 0, 0, 0, 0 };
    }
    if (out_count() > 1 && !(w->flags & UI_WIN_FULLSCREEN)) {
        int cur = out_of(w), no = out_count() < TL_OUTS ? out_count() : TL_OUTS;
        for (int i = 0; i < no; i++) {                /* in the order they stand */
            int k = out_number(i) - 1;
            if (k < 0 || k >= no) continue;
            ksnprintf(out_lab[k], sizeof out_lab[k], "Monitor %d%s", k + 1, i == 0 ? " (main)" : "");
            out_items[k] = (struct ui_menu_item){ out_lab[k], CM_OUT0 + i, 0, 0, i == cur ? UI_MI_CHECKED : 0, 0, 0 };
        }
        it[n++] = (struct ui_menu_item){ "Move to monitor", 0, 0, 0, 0, out_items, no };
    }
    it[n++] = (struct ui_menu_item){ "Tile all windows", CM_TILE, MOD_LGUI, KEY_T, 0, 0, 0 };
    it[n++] = (struct ui_menu_item){ "Keep windows tiled", CM_AUTO, 0, 0, auto_on ? UI_MI_CHECKED : 0, 0, 0 };
    if (tab_ok(w)) {
        int nt = 0;
        struct tgrp *own = grp_of(w->id, 0);
        for (int i = 0; i < sh_nwins && nt < 8; i++) {
            const struct sh_win *o = &sh_wins[i];
            if (o->id == w->id || !tab_ok(o) || (o->state & SH_WIN_HIDDEN) || (own && grp_of(o->id, 0) == own)) continue;
            ksnprintf(tab_lab[nt], sizeof tab_lab[nt], "%s", o->title[0] ? o->title : "Window");
            tab_ids[nt] = o->id;
            tab_items[nt] = (struct ui_menu_item){ tab_lab[nt], CM_TAB0 + nt, 0, 0, 0, 0, 0 };
            nt++;
        }
        it[n++] = (struct ui_menu_item){ 0, 0, 0, 0, 0, 0, 0 };
        if (nt) it[n++] = (struct ui_menu_item){ "Add a tab", 0, 0, 0, 0, tab_items, nt };
        if (own) it[n++] = (struct ui_menu_item){ "Take out of the tabs", CM_TABOUT, 0, 0, 0, 0, 0 };
        if (!nt && !own) n--;
    }
    return n;
}

void tile_menu_cmd(struct sh_win *w, int command)
{
    if (command >= CM_SNAP0 && command < CM_SNAP0 + 6) { snap_to(w, command - CM_SNAP0 + 1, out_of(w), 0); return; }
    if (command >= CM_OUT0 && command < CM_OUT0 + TL_OUTS) { if (command - CM_OUT0 != out_of(w)) move_to_out(w, command - CM_OUT0); return; }
    if (command >= CM_TAB0 && command < CM_TAB0 + 8) {
        uint32_t o = tab_ids[command - CM_TAB0];
        if (wm_shwin(o)) tile_tab_join(o, w->id);     /* the one picked joins this window's tabs and shows */
        return;
    }
    switch (command) {
    case CM_TILE: tile_all(); break;
    case CM_AUTO: auto_set(!auto_on); break;
    case CM_TABOUT: tile_tab_detach(w->id, 1); break;
    case CM_UNSNAP: unsnap(w); break;
    }
}

/* the scale changed: what was drawn is gone */
void tile_rescale(void) { tile_drag_cancel(); tg_rev++; }
