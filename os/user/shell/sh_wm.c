/* sh_wm.c -- dv-shell's window policy (stage 3; protocol 2 in
 * kernel/devshell.h).  The kernel keeps the windows' content and composites;
 * this file decides:
 *   - the title bars: each window's title bar is drawn here (wm.c's look) into
 *     a buffer the kernel copies into the window (SHE_DECO / SHQ_DECO); the
 *     kernel draws the window icon for us under it (rows UI_TITLE_H..);
 *   - the pointer on a frame: the title buttons (hover, press, click), moving
 *     by the title bar, resizing by the edges, a double click maximises, a
 *     right click opens the window menu;
 *   - focus: a press raises and focuses its window; when nothing has the focus
 *     (a window closed or was minimised) the topmost shown one gets it;
 *   - Alt+Tab, Alt+F4, Super+Up / Super+Down;
 *   - the popup menus (the kernel apps' too: SHE_KMENU) and the toasts.
 * Markers are wm.c's ("wm: titlebar", "wm: moved", "wm: closebox", "wm: alttab",
 * "wm: alt+f4" ...), so the drive scripts read the same on both shells.
 * Scaling: the window records are logical here (dv_shell.c); a title bar is drawn TITLE_LH logical pixels high into the
 * real rows the compositor gave it (SHE_DECO's rows less the 48 icon rows), and the window ops go out in screen pixels. */
#include "sh.h"

#define NFR 32
#define TITLE_LH 40            /* the title bar, logical (UI_TITLE_H at 100 %) */

struct frame {
    uint32_t win;
    uint32_t *px;
    size_t bytes;
    int stride, rows;
    int hover, press;            /* title buttons: 1 close 2 max 3 min */
    /* what was drawn last */
    int d_ok, d_w, d_active, d_hover, d_press, d_max, d_mb, d_flags, d_icon;
    uint32_t d_rev, d_tabrev;
    const struct sh_app *d_app;
    char d_title[64];
};
static struct frame frs[NFR];
static int grab_have;

/* ------------------------------------------------------------------ helpers */
struct sh_win *wm_shwin(uint32_t id)
{
    for (int i = 0; i < sh_nwins; i++) if (sh_wins[i].id == id) return &sh_wins[i];
    return 0;
}

const char *sh_log_title(const struct sh_win *w)
{
    static char b[4][72];
    static int k;
    char *o = b[k++ & 3];
    if (w->flags & UI_WIN_PRIVATE_TITLE) {
        int n = 0;
        for (const unsigned char *q = (const unsigned char *)w->title; *q; q++) n += (*q & 0xC0) != 0x80;
        ksnprintf(o, 72, "title (%d chars)", n);
        return o;
    }
    int n = 0;
    for (const char *t = w->title; *t && n < 62; t++) o[n++] = *t == '"' ? '\'' : *t;
    o[n] = 0;
    return o;
}

static int iabs_(int v) { return v < 0 ? -v : v; }

static void wop(uint32_t win, int op, int x, int y, int w, int h)
{
    uint8_t b[24];
    if (op == SH_WOP_MOVE || op == SH_WOP_GEOM || op == SH_WOP_UNMAX_AT) {   /* scaling: screen pixels */
        x = gfx_px(x); y = gfx_px(y);
        w = op == SH_WOP_GEOM ? gfx_px(w) : op == SH_WOP_UNMAX_AT ? gfx_px(w) : w;
        h = op == SH_WOP_GEOM ? gfx_px(h) : h;
    }
    uint32_t v[6] = { win, (uint32_t)op, (uint32_t)x, (uint32_t)y, (uint32_t)w, (uint32_t)h };
    for (int i = 0; i < 6; i++) { b[i * 4] = (uint8_t)v[i]; b[i * 4 + 1] = (uint8_t)(v[i] >> 8); b[i * 4 + 2] = (uint8_t)(v[i] >> 16); b[i * 4 + 3] = (uint8_t)(v[i] >> 24); }
    sh_request(SHQ_WOP, b, sizeof b);
}

void sh_win_move(uint32_t win, int x, int y) { wop(win, 6, x, y, 0, 0); }
void sh_wop(uint32_t win, int op, int x, int y, int w, int h) { wop(win, op, x, y, w, h); }   /* sh_tile.c */

static int title_buttons(const struct sh_win *w)
{
    if (w->flags & UI_WIN_FULLSCREEN) return 0;
    if (w->flags & UI_WIN_DIALOG) return (w->flags & UI_WIN_NO_CLOSE) ? 0 : 1;
    return (w->flags & UI_WIN_RESIZABLE) ? 3 : ((w->flags & UI_WIN_NO_TASKBAR) ? 1 : 2);
}

/* the Simple desktop (sh_home.c): bigger title buttons, Close with its word (SB_* logical) */
#define SB_CLOSE_W 108
#define SB_H       32
#define SB_W       36
static int simple_frames(const struct sh_win *w) { return sh_simple_on && w->cw >= 300; }

static void button_centre(const struct sh_win *w, int b, int *cx, int *cy)
{
    *cy = TITLE_LH / 2;
    if (simple_frames(w)) {
        *cx = b == 1 ? w->cw - 8 - SB_CLOSE_W / 2 : w->cw - 8 - SB_CLOSE_W - 10 - SB_W / 2 - (b - 2) * (SB_W + 10);
        return;
    }
    *cx = w->cw - 26 - (b - 1) * 30;
}

static int button_half_w(const struct sh_win *w, int b)
{
    return simple_frames(w) ? (b == 1 ? SB_CLOSE_W / 2 : SB_W / 2) : 13;
}

/* how wide the title buttons are, from the right end in (the title or the tabs end before them) */
static int buttons_w(const struct sh_win *w)
{
    int nb = title_buttons(w);
    return simple_frames(w) ? (nb ? SB_CLOSE_W + (nb - 1) * (SB_W + 10) + 12 : 0) : nb * 30;
}

static int button_at(const struct sh_win *w, int x, int y)
{
    int n = title_buttons(w);
    for (int b = 1; b <= 3 && b <= n; b++) {
        int bb = (n == 2 && b == 2) ? 3 : b, cx, cy, hw = button_half_w(w, b), hh = simple_frames(w) ? SB_H / 2 + 2 : 13;
        button_centre(w, b, &cx, &cy);
        if (x >= cx - hw && x < cx + hw && y >= cy - hh && y < cy + hh) return bb;
    }
    return 0;
}

static ui_color title_c0(int active)
{
    return ui_tint(active ? UI_T_TITLE_ACT0 : UI_T_TITLE_IN0);       /* appearance: from the accent */
}

static ui_color title_c1(int active)
{
    return ui_tint(active ? UI_T_TITLE_ACT1 : UI_T_TITLE_IN1);
}

/* ------------------------------------------------------------------ title bars */
static struct frame *frame_of(uint32_t win)
{
    for (int i = 0; i < NFR; i++) if (frs[i].px && frs[i].win == win) return &frs[i];
    return 0;
}

static void frame_drop(struct frame *f)
{
    if (f->px) dv_munmap(f->px, f->bytes);
    memset(f, 0, sizeof *f);
}

/* the window's icon at 16 or 48 px, as the kernel drew it under the title bar; 0 none */
static int frame_icon(const struct frame *f, int size, struct image *im)
{
    if (!f || !f->px) return 0;
    memset(im, 0, sizeof *im);
    im->px = f->px + (size_t)(f->rows - 48) * (size_t)f->stride + (size == 48 ? 16 : 0);   /* under the title bar's rows */
    im->w = im->h = size;
    im->stride = f->stride;
    im->has_alpha = 1;
    return 1;
}

/* the picture of a window's program: the app's own, else what the compositor drew for the title bar, else the icon's number */
void sh_win_icon(ui_gc *g, const struct sh_win *w, int size, int x, int y)
{
    const struct sh_app *a = sh_win_app(w);
    struct image im;
    if (a) sh_app_icon(g, a, size, x, y);
    else if (w->icon > 0 && frame_icon(frame_of(w->id), size > 16 ? 48 : 16, &im)) ui_image_scaled(g, x, y, size, size, &im);
    else ui_icon(g, w->icon > 0 && w->icon < UI_ICON_DYN ? w->icon : UI_ICON_PROGRAM, size, x, y);
}

static void frame_paint(struct frame *f, const struct sh_win *w)
{
    int active = (w->state & SH_WIN_FOCUSED) != 0, pw = w->pcw, th = f->rows - 48;
    if (pw > f->stride) pw = f->stride;
    if (th < 1) th = 1;
    int W = sh_lceil(pw);                       /* scaling: logical, covering the real width */
    ui_gc gg, *g = &gg;
    gfx_gc_init(g, f->px, f->stride, pw, th, 0);
    gfx_hgradient(g, 0, 0, W, TITLE_LH, title_c0(active), title_c1(active));
    if (active) ui_fill(g, 0, 0, W, TITLE_LH / 2, UI_ARGB(18, 255, 255, 255));
    ui_fill(g, 0, 0, W, 1, UI_ARGB(active ? 60 : 30, 255, 255, 255));
    ui_color tc = active ? ui_tint(UI_T_TITLE_TEXT) : ui_color_of(UI_C_TEXT_DIM);
    int x = 14;
    f->d_app = sh_win_app(w);
    int nb = title_buttons(w);
    int simple = simple_frames(w), bw = buttons_w(w);
    if (tile_tabs(w->id) >= 2) tile_tabs_paint(g, w, bw, active, tc);   /* wm-tiling: a tab for each window of the group */
    else {
        if (w->icon > 0) {
            sh_win_icon(g, w, 16, x, (TITLE_LH - 16) / 2);
            x += 24;
        }
        const struct font *fn = ui_font(UI_FONT_BOLD);
        struct ui_rect tb = { x, (TITLE_LH - fn->line_h) / 2, W - x - 16 - bw, fn->line_h };
        ui_text_box(g, fn, tb, w->title, tc, UI_TEXT_ELLIPSIS);
    }
    for (int b = 1; b <= nb; b++) {
        int kind = (nb == 2 && b == 2) ? 3 : b, cx, cy;
        button_centre(w, b, &cx, &cy);
        int hot = f->hover == kind, pressed = hot && f->press == kind;
        ui_color bg;
        if (hot) bg = kind == 1 ? UI_HEX(0xF0506E) : kind == 2 ? UI_HEX(0x34C3A0) : UI_HEX(0xF2B544);
        else bg = active ? UI_ARGB(70, 255, 255, 255) : (ui_cur_theme.dark ? UI_ARGB(40, 255, 255, 255) : UI_ARGB(40, 60, 30, 90));
        if (simple && kind == 1 && !hot) bg = UI_HEX(0xC8364F);         /* Close stands out: red, with its word */
        if (pressed) bg = gfx_lerp(bg, UI_HEX(0x000000), 50) | 0xFF000000u;
        if (simple) {
            int hw = button_half_w(w, b);
            ui_fill_round(g, cx - hw, cy - SB_H / 2, 2 * hw, SB_H, SB_H / 2, bg);
            ui_frame_round(g, cx - hw, cy - SB_H / 2, 2 * hw, SB_H, SB_H / 2, 1, UI_ARGB(90, 255, 255, 255));
        } else gfx_circle(g, cx * 2, cy * 2, 18, bg);
        ui_color gc = hot ? UI_HEX(0x0C2526) : (active ? UI_ARGB(230, 255, 255, 255) : ui_color_of(UI_C_TEXT_DIM));
        if (simple && kind == 1) {                                     /* an X and the word */
            const struct font *fw = ui_font(UI_FONT_BOLD);
            ui_color wc = hot ? UI_HEX(0x0C2526) : UI_HEX(0xFFFFFF);
            int tw = ui_text_width(fw, "Close", -1), x0 = cx - (tw + 18) / 2;
            for (int d = 0; d < 2; d++) {
                ui_line(g, x0 + d, cy - 5, x0 + 10 + d, cy + 5, wc);
                ui_line(g, x0 + d, cy + 5, x0 + 10 + d, cy - 5, wc);
            }
            ui_text(g, fw, x0 + 18, cy - fw->line_h / 2, "Close", -1, wc);
        } else if (simple && kind == 2) {
            if (w->state & SH_WIN_MAX) {
                ui_frame(g, cx - 5, cy - 2, 8, 8, 2, gc);
                ui_frame(g, cx - 2, cy - 5, 8, 8, 1, gfx_alpha(gc, 160));
            } else ui_frame(g, cx - 6, cy - 6, 12, 12, 2, gc);
        } else if (simple) ui_fill(g, cx - 6, cy + 1, 12, 3, gc);
        else if (kind == 1) {
            ui_line(g, cx - 3, cy - 3, cx + 3, cy + 3, gc);
            ui_line(g, cx - 3, cy + 3, cx + 3, cy - 3, gc);
            ui_line(g, cx - 3, cy - 2, cx + 2, cy + 3, gfx_alpha(gc, 120));
            ui_line(g, cx - 2, cy - 3, cx + 3, cy + 2, gfx_alpha(gc, 120));
        } else if (kind == 2) {
            if (w->state & SH_WIN_MAX) {
                ui_frame(g, cx - 3, cy - 1, 5, 5, 1, gc);
                ui_frame(g, cx - 1, cy - 3, 5, 5, 1, gfx_alpha(gc, 160));
            } else ui_frame(g, cx - 4, cy - 4, 8, 8, 1, gc);
        } else ui_fill(g, cx - 4, cy, 8, 2, gc);
    }
    if (!w->mb_h) ui_fill(g, 0, TITLE_LH - 1, W, 1, ui_cur_theme.dark ? UI_ARGB(120, 0, 0, 0) : UI_ARGB(40, 40, 0, 80));
    f->d_ok = 1; f->d_w = w->pcw; f->d_active = active; f->d_hover = f->hover; f->d_press = f->press;
    f->d_max = (w->state & SH_WIN_MAX) != 0; f->d_mb = w->mb_h; f->d_flags = (int)w->flags; f->d_icon = w->icon;
    f->d_rev = w->deco_rev;
    f->d_tabrev = tile_tab_rev(w->id);
    strlcpy(f->d_title, w->title, sizeof f->d_title);
    uint8_t b[12];
    uint32_t v[3] = { w->id, (uint32_t)w->pcw, w->deco_rev ? w->deco_rev : 1 };      /* the width the compositor knows */
    for (int i = 0; i < 3; i++) { b[i * 4] = (uint8_t)v[i]; b[i * 4 + 1] = (uint8_t)(v[i] >> 8); b[i * 4 + 2] = (uint8_t)(v[i] >> 16); b[i * 4 + 3] = (uint8_t)(v[i] >> 24); }
    sh_request(SHQ_DECO, b, sizeof b);
}

static void frame_update(struct frame *f, const struct sh_win *w, int force)
{
    if (!f || !w || (w->flags & UI_WIN_FULLSCREEN)) return;
    int active = (w->state & SH_WIN_FOCUSED) != 0;
    if (!force && f->d_ok && f->d_w == w->pcw && f->d_active == active && f->d_hover == f->hover && f->d_press == f->press &&
        f->d_max == ((w->state & SH_WIN_MAX) != 0) && f->d_mb == w->mb_h && f->d_flags == (int)w->flags &&
        f->d_icon == w->icon && f->d_app == sh_win_app(w) && f->d_rev == w->deco_rev && f->d_tabrev == tile_tab_rev(w->id) &&
        !strcmp(f->d_title, w->title)) return;
    frame_paint(f, w);
}

/* sh_tile.c: a tab bar changed (a tab came or went, another shows, the pointer is on another tab) */
void wm_frame_redraw(uint32_t win)
{
    struct sh_win *w = wm_shwin(win);
    if (w) frame_update(frame_of(win), w, 0);
}

void wm_frames_theme(void)
{
    for (int i = 0; i < NFR; i++) {
        struct frame *f = &frs[i];
        struct sh_win *w = f->px ? wm_shwin(f->win) : 0;
        if (w) frame_update(f, w, 1);
    }
}

void wm_ev_deco(uint32_t win, uint32_t map, int stride, int rows)
{
    struct frame *f = frame_of(win);
    if (f) frame_drop(f);
    for (int i = 0; i < NFR && !f; i++) if (!frs[i].px) f = &frs[i];
    if (!f || stride <= 0 || rows <= 0) return;
    size_t bytes = ((size_t)stride * (size_t)rows * 4 + 4095) & ~(size_t)4095;
    void *px = dv_mmap(0, bytes, DV_PROT_READ | DV_PROT_WRITE, DV_MAP_SHARED, sh_fd(), (long)map << SH_LAYER_SPAN_SHIFT);
    if (px == DV_MAP_FAILED || ((long)px < 0 && (long)px > -4096)) { klog(KLOG_WARN, "dv-shell: title bar %u: mmap failed", win); return; }
    memset(f, 0, sizeof *f);
    f->win = win;
    f->px = px;
    f->bytes = bytes;
    f->stride = stride;
    f->rows = rows;
    struct sh_win *w = wm_shwin(win);
    if (w) frame_update(f, w, 1);
}

/* ------------------------------------------------------------------ the pointer on frames
 * drag.grab is the window whose frame got the press (its events, part 5, come until the buttons are up); drag.win
 * the one that moves: the same, but for a tab dragged out of its group (wm-tiling, sh_tile.c).  Kinds: 1 a move,
 * 2 a resize, 3 a press on a tab (along the bar it moves the tab; out of the bar the tab becomes a window, a move). */
static struct {
    int kind; uint32_t win, grab; int edges; struct ui_rect r0; int px, py, dx, dy; int unmax, moved, mods;
} drag;

static void drag_begin(int kind, const struct sh_win *w, int edges, int sx, int sy)
{
    drag.kind = kind;
    drag.win = drag.grab = w->id;
    drag.edges = edges;
    drag.r0.x = w->x; drag.r0.y = w->y; drag.r0.w = w->cw; drag.r0.h = w->top + w->ch;
    drag.px = sx; drag.py = sy;
    drag.dx = sx - w->x; drag.dy = sy - w->y;
    drag.unmax = drag.moved = 0;
}

static void frame_set_hover(uint32_t win, int hb)
{
    struct frame *f = frame_of(win);
    if (!f || f->hover == hb) return;
    f->hover = hb;
    struct sh_win *w = wm_shwin(win);
    if (w) frame_update(f, w, 0);
}

static void win_menu_cb(void *arg, int command, int index)
{
    (void)index;
    uint32_t win = (uint32_t)(uintptr_t)arg;
    struct sh_win *w = wm_shwin(win);
    if (!w || command <= 0) return;
    if (command == 1) wop(win, SH_WOP_MIN, 0, 0, 0, 0);
    else if (command == 2) wop(win, SH_WOP_MAX, !(w->state & SH_WIN_MAX), 0, 0, 0);
    else if (command == 3) wop(win, SH_WOP_CLOSE, 0, 0, 0, 0);
    else tile_menu_cmd(w, command);              /* wm-tiling: docking, tiling, tabs */
}

static void win_menu(struct sh_win *w, int x, int y)
{
    static struct ui_menu_item it[16];
    int nb = title_buttons(w), n = 0;
    if (nb >= 2 && !(w->flags & UI_WIN_DIALOG)) it[n++] = (struct ui_menu_item){ "Minimize", 1, 0, 0, 0, 0, 0 };
    if (nb == 3) it[n++] = (struct ui_menu_item){ (w->state & SH_WIN_MAX) ? "Restore" : "Maximize", 2, 0, 0, 0, 0, 0 };
    if (n) it[n++] = (struct ui_menu_item){ 0, 0, 0, 0, 0, 0, 0 };
    if (!(w->flags & UI_WIN_DIALOG)) {
        int k = tile_menu_items(w, it, n);
        if (k > n) { n = k; it[n++] = (struct ui_menu_item){ 0, 0, 0, 0, 0, 0, 0 }; }
    }
    it[n++] = (struct ui_menu_item){ "Close", 3, 0, 0, (w->flags & UI_WIN_NO_CLOSE) ? UI_MI_DISABLED : 0, 0, 0 };
    sh_menu_popup(x, y, it, n, "Window", win_menu_cb, (void *)(uintptr_t)w->id, 200);
}

static void drag_motion(struct sh_win *w, int sx, int sy)
{
    if (!drag.moved) {                          /* a click on the title bar moves nothing */
        if (iabs_(sx - drag.px) + iabs_(sy - drag.py) < 4) return;
        drag.moved = 1;
    }
    if (drag.kind == 3) {                       /* a tab: along its bar, or out of it */
        struct sh_win *g = wm_shwin(drag.win);
        if (!g) return;
        int out = sy < g->y - 24 || sy > g->y + TITLE_LH + 24 || sx < g->x - 24 || sx > g->x + g->cw + 24;
        if (!out) { tile_tab_reorder(g, drag.win, buttons_w(g), sx - g->x); return; }
        drag.dx = drag.px - g->x;
        drag.dy = drag.py - g->y;
        if (drag.dx > g->cw - 60) drag.dx = g->cw / 2;
        drag.r0.x = g->x; drag.r0.y = g->y; drag.r0.w = g->cw; drag.r0.h = g->top + g->ch;
        tile_tab_detach(drag.win, 0);
        drag.kind = 1;
        w = g;
        ui_mk("wm: titlebar \"%s\" (a tab dragged out)", sh_log_title(w));
    }
    if (drag.kind == 1) {
        if (drag.unmax) {                       /* unmaximised under the pointer: re-anchor once the size is known */
            if (w->state & SH_WIN_MAX) return;
            drag.unmax = 0;
            drag.dx = drag.px - w->x;
        }
        int nx = sx - drag.dx, ny = sy - drag.dy;
        struct ui_rect wa;
        tile_work_at(sx, sy, &wa);              /* multimon: the title bar stays on the monitor under the pointer */
        if (ny < wa.y) ny = wa.y;
        if (ny > wa.y + wa.h - 24) ny = wa.y + wa.h - 24;
        if (w->state & SH_WIN_MAX) {
            wop(w->id, SH_WOP_UNMAX_AT, sx, ny, drag.dx, 0);
            drag.unmax = 1;
            drag.px = sx;
            return;
        }
        if (tile_drag_unsnap(w, sx, ny, &drag.r0, &drag.dx)) { tile_drag(w, sx, sy, drag.mods); return; }   /* docked: its own size back */
        struct ui_rect r = { nx, ny, w->cw, w->top + w->ch };
        tile_magnet(w, 15, drag.mods, &r);      /* the edges cling to the screen's and the other windows' */
        wop(w->id, SH_WOP_MOVE, r.x, r.y, 0, 0);
        tile_drag(w, sx, sy, drag.mods);        /* at a monitor's edge: where it would dock; on a title bar: a tab */
    } else if (drag.kind == 2) {
        int dx = sx - drag.px, dy = sy - drag.py;
        struct ui_rect r = drag.r0;
        if (drag.edges & 2) r.w += dx;
        if (drag.edges & 8) r.h += dy;
        if (drag.edges & 1) { int nw = r.w - dx; if (nw < w->min_w) nw = w->min_w; r.x += r.w - nw; r.w = nw; }
        if (drag.edges & 4) { int nh = r.h - dy; if (nh < w->min_h + w->top) nh = w->min_h + w->top; r.y += r.h - nh; r.h = nh; }
        tile_magnet(w, drag.edges, drag.mods, &r);
        wop(w->id, SH_WOP_GEOM, r.x, r.y, r.w, r.h);
    }
}

void wm_ev_winptr(uint32_t win, int part, int fx, int fy, int sx, int sy, uint32_t buttons, uint32_t changed, int clicks,
                  uint32_t mods)
{
    struct sh_win *w = wm_shwin(win);
    if (!w) return;
    uint32_t down = changed & buttons, up = changed & ~buttons;
    int kind = part & 0xFF, edges = part >> 8;
    struct frame *f = frame_of(win);
    if (kind == 4) { frame_set_hover(win, 0); tile_tab_hover(win, -1, 0); return; }
    if (kind == 5) {                            /* everything after a press on the frame */
        drag.mods = (int)mods;
        struct sh_win *dw = drag.kind && drag.grab == win ? wm_shwin(drag.win) : 0;
        if (drag.kind && drag.grab == win && !dw) { drag.kind = 0; tile_drag_cancel(); }
        if (dw && !up) { drag_motion(dw, sx, sy); return; }
        if (f && f->press && !up) { frame_set_hover(win, button_at(w, fx, fy) == f->press ? f->press : 0); return; }
        if (!(up & INPUT_BTN_LEFT)) return;
        if (dw) {
            int k = drag.kind;
            drag.kind = 0;
            if (k == 3 || !drag.moved) { tile_drag_cancel(); return; }
            ui_mk("wm: %s \"%s\" from %d,%d,%d,%d to %d,%d,%d,%d", k == 1 ? "moved" : "resized", sh_log_title(dw),
                  drag.r0.x, drag.r0.y, drag.r0.w, drag.r0.h, dw->x, dw->y, dw->cw, dw->top + dw->ch);
            if (k != 1 || !tile_drop(dw, &drag.r0, sx, sy)) wop(dw->id, SH_WOP_LOG, 0, 0, 0, 0);
            return;
        }
        if (f && f->press) {
            int b = f->press;
            f->press = 0;
            int hit = button_at(w, fx, fy) == b;
            frame_set_hover(win, hit ? b : 0);
            frame_update(f, w, 0);
            if (!hit) return;
            if (b == 1) { ui_mk("wm: closebox \"%s\"", sh_log_title(w)); wop(win, SH_WOP_CLOSE, 0, 0, 0, 0); }
            else if (b == 2) { ui_mk("wm: maxbox \"%s\"", sh_log_title(w)); wop(win, SH_WOP_MAX, !(w->state & SH_WIN_MAX), 0, 0, 0); }
            else { ui_mk("wm: minbox \"%s\"", sh_log_title(w)); wop(win, SH_WOP_MIN, 0, 0, 0, 0); }
        }
        return;
    }
    int tclose = 0, tab = kind == 1 && !button_at(w, fx, fy) ? tile_tab_at(w, buttons_w(w), fx, fy, &tclose) : -1;
    if (!down) {                                /* hovering */
        frame_set_hover(win, kind == 1 ? button_at(w, fx, fy) : 0);
        tile_tab_hover(win, tab, tclose);
        return;
    }
    if (tab >= 0 && (down & INPUT_BTN_MIDDLE)) { tile_tab_press(w, tab, 1); return; }   /* a middle click closes a tab */
    wop(win, SH_WOP_FOCUS, 0, 0, 0, 0);         /* a press: focus and raise */
    if (kind == 3) return;
    if (down & INPUT_BTN_RIGHT) {
        if (kind == 1) win_menu(w, sx, sy);
        return;
    }
    if (!(down & INPUT_BTN_LEFT)) return;
    drag.mods = (int)mods;
    if (kind == 2) {
        drag_begin(2, w, edges, sx, sy);
        ui_mk("wm: grip \"%s\"", sh_log_title(w));
        return;
    }
    int b = button_at(w, fx, fy);
    if (b) {
        if (f) { f->press = b; f->hover = b; frame_update(f, w, 0); }
        return;
    }
    if (clicks == 2 && (w->flags & UI_WIN_RESIZABLE)) { wop(win, SH_WOP_MAX, !(w->state & SH_WIN_MAX), 0, 0, 0); return; }
    if (tab >= 0) {                             /* a tab: it shows, and a drag may follow */
        uint32_t id = tile_tab_press(w, tab, tclose);
        struct sh_win *t = id ? wm_shwin(id) : 0;
        if (!t) return;
        drag_begin(3, t, 0, sx, sy);
        drag.grab = win;
        return;
    }
    drag_begin(1, w, 0, sx, sy);
    ui_mk("wm: titlebar \"%s\"", sh_log_title(w));
}

/* ------------------------------------------------------------------ the window list changed */
static uint32_t focus_asked;

/* the taskbar's Home (sh_home.c): every shown window down */
void sh_wm_min_all(void)
{
    for (int i = 0; i < sh_nwins; i++) {
        const struct sh_win *w = &sh_wins[i];
        if ((w->state & (SH_WIN_MIN | SH_WIN_HIDDEN)) || (w->flags & (UI_WIN_NO_TASKBAR | UI_WIN_DIALOG))) continue;
        wop(w->id, SH_WOP_MIN, 0, 0, 0, 0);
    }
}

/* the Simple desktop: a new window that can be resized opens over the whole screen (once: it may be made smaller) */
static void simple_maximise(void)
{
    static uint32_t seen[64];
    static int nseen, primed;
    uint32_t now_ids[64];
    int n = 0;
    for (int i = 0; i < sh_nwins && n < 64; i++) {
        struct sh_win *w = &sh_wins[i];
        now_ids[n++] = w->id;
        int known = 0;
        for (int k = 0; k < nseen && !known; k++) known = seen[k] == w->id;
        if (known || !primed || !sh_simple_on) continue;
        if (!(w->flags & UI_WIN_RESIZABLE) || (w->flags & (UI_WIN_DIALOG | UI_WIN_NO_TASKBAR | UI_WIN_FULLSCREEN)) ||
            (w->state & (SH_WIN_MAX | SH_WIN_HIDDEN))) continue;
        wop(w->id, SH_WOP_MAX, 1, 0, 0, 0);
        ui_mk("wm: simple maximise window %u", w->id);
    }
    memcpy(seen, now_ids, (size_t)n * sizeof now_ids[0]);
    nseen = n;
    primed = 1;                                   /* the windows there when the shell started stay as they are */
}

void wm_ev_wins(void)
{
    simple_maximise();
    for (int i = 0; i < NFR; i++)               /* the title bars of windows that went */
        if (frs[i].px && !wm_shwin(frs[i].win)) frame_drop(&frs[i]);
    if (drag.kind && (!wm_shwin(drag.win) || !wm_shwin(drag.grab))) { drag.kind = 0; tile_drag_cancel(); }
    tile_wins();                                /* wm-tiling: tab groups, docked windows, keep tiled */
    struct sh_win *top = 0;
    int focused = 0;
    for (int i = 0; i < sh_nwins; i++) {
        struct sh_win *w = &sh_wins[i];
        struct frame *f = frame_of(w->id);
        if (f) frame_update(f, w, 0);
        if (w->state & SH_WIN_FOCUSED) focused = 1;
        if (w->state & (SH_WIN_MIN | SH_WIN_HIDDEN)) continue;
        if (!top || w->z > top->z) top = w;
    }
    /* nothing focused (a window closed or was minimised): the topmost shown one */
    if (!focused && top && focus_asked != top->id) {
        focus_asked = top->id;
        wop(top->id, SH_WOP_FOCUS, 0, 0, 0, 0);
    } else if (focused) focus_asked = 0;
}

/* ------------------------------------------------------------------ Alt+Tab */
static struct ui_layer *at_layer;
static uint32_t at_list[16];
static int at_n, at_sel, at_on;

static void at_paint(void)
{
    ui_gc g;
    wm_layer_gc(at_layer, &g);
    int W = at_layer->w, H = at_layer->h;
    gfx_clear(&g, 0, 0, W, H, 0);
    ui_fill_round(&g, 0, 0, W, H, 18, UI_TINT_A(UI_T_PANEL, ui_cur_theme.dark ? 235 : 240));
    ui_frame_round(&g, 0, 0, W, H, 18, 1, ui_color_of(UI_C_BORDER));
    const struct font *f = ui_font(UI_FONT_SMALL);
    for (int i = 0; i < at_n; i++) {
        int x = 20 + i * 132, y = 20;
        struct sh_win *w = wm_shwin(at_list[i]);
        if (!w) continue;
        if (i == at_sel) {
            ui_fill_round(&g, x, y, 124, 136, 12, gfx_alpha(ui_cur_theme.accent, 90));
            ui_frame_round(&g, x, y, 124, 136, 12, 2, ui_cur_theme.accent);
        }
        sh_win_icon(&g, w, 48, x + 38, y + 22);
        struct ui_rect tb = { x + 8, y + 88, 108, f->line_h * 2 };
        ui_text_box(&g, f, tb, w->title, ui_color_of(UI_C_TEXT), UI_ALIGN_CENTER | UI_TEXT_ELLIPSIS);
    }
    wm_layer_damage(at_layer);
}

static void at_end(int commit)
{
    if (!at_on) return;
    at_on = 0;
    if (at_layer) wm_layer_free(at_layer);
    at_layer = 0;
    if (commit && at_sel < at_n && wm_shwin(at_list[at_sel])) wop(at_list[at_sel], SH_WOP_FOCUS, 0, 0, 0, 0);
}

static void at_start(int back)
{
    at_n = 0;
    struct sh_win *ord[32];
    int n = 0;
    for (int i = 0; i < sh_nwins; i++) {        /* shown ones, topmost first */
        struct sh_win *w = &sh_wins[i];
        if ((w->flags & UI_WIN_NO_TASKBAR) || w->owner || (w->state & (SH_WIN_MIN | SH_WIN_HIDDEN))) continue;
        int k = n++;
        while (k > 0 && ord[k - 1]->z < w->z) { ord[k] = ord[k - 1]; k--; }
        ord[k] = w;
    }
    for (int i = 0; i < n && at_n < 12; i++) at_list[at_n++] = ord[i]->id;
    for (int i = 0; i < sh_nwins && at_n < 12; i++) {   /* minimised ones last */
        struct sh_win *w = &sh_wins[i];
        if ((w->state & SH_WIN_MIN) && !(w->flags & UI_WIN_NO_TASKBAR)) at_list[at_n++] = w->id;
    }
    if (at_n < 2) { at_n = 0; return; }
    at_on = 1;
    at_sel = back ? at_n - 1 : 1;
    int W = 24 + at_n * 132 + 16, H = 176;
    at_layer = wm_layer_new(LK_ALTTAB, (sh_scr_w - W) / 2, (sh_work_h - H) / 2, W, H, 1);
    if (!at_layer) { at_on = 0; return; }
    at_layer->radius = 18;
    at_layer->shadow = GFX_SH_SMALL;
    at_layer->visible = 1;
    at_paint();
    ui_mk("wm: alttab n=%d sel=\"%s\"", at_n, sh_log_title(wm_shwin(at_list[at_sel])));
}

static void at_step(int back)
{
    at_sel = (at_sel + (back ? at_n - 1 : 1)) % at_n;
    at_paint();
    ui_mk("wm: alttab sel=\"%s\"", sh_log_title(wm_shwin(at_list[at_sel])));
}

static struct sh_win *focused_win(void)
{
    for (int i = 0; i < sh_nwins; i++) if (sh_wins[i].state & SH_WIN_FOCUSED) return &sh_wins[i];
    return 0;
}

void wm_ev_hotkey(int key)
{
    struct sh_win *w = focused_win();
    switch (key) {
    case 1: case 2:
        grab_have |= 2;                         /* the kernel grabbed the keys for us */
        ui_menu_close_all();
        sm_close();
        if (at_on) at_step(key == 2);
        else at_start(key == 2);
        break;
    case 3:
        ui_mk("wm: alt+f4");
        if (w) wop(w->id, SH_WOP_CLOSE, 0, 0, 0, 0);
        break;
    case 4: case 5: case 6: case 7: case 8: case 9: case 10: case 11: case 12:
        /* wm-tiling: Super+arrows dock, PageUp/Down tabs, T tiles, Super+Shift+Left/Right to the monitor beside */
        tile_key(w, key);
        break;
    }
}

/* keys while the shell holds them (Alt+Tab, a menu); 1 = used */
int wm_key(const struct input_key *k)
{
    if (ui_menu_open_any()) { ui_menu_route_key(k); return 1; }
    if (!at_on) return 0;
    if (!k->down && (k->code == KEY_LEFTALT || k->code == KEY_RIGHTALT)) { at_end(1); return 1; }
    if (k->down && k->code == KEY_TAB) { at_step((k->mods & MOD_SHIFT) != 0); return 1; }
    if (k->down && k->code == KEY_ESC) { at_end(0); return 1; }
    return 1;
}

/* the grabs follow what is open: a menu takes the pointer and the keys, Alt+Tab the keys, a drag in the Start menu the pointer */
void wm_grab_sync(void)
{
    int want = (ui_menu_open_any() || qs_is_open() ? 3 : 0) | (at_on ? 2 : 0) | (sm_holds() ? 1 : 0);
    if (want == grab_have) return;
    grab_have = want;
    sh_simple(SHQ_GRAB, (uint32_t)want);
}

/* ------------------------------------------------------------------ the kernel apps' popup menus */
static struct { uint32_t serial; struct ui_menu_item it[40]; char lab[40][64]; char title[48]; } km;

static void km_cb(void *arg, int command, int index)
{
    uint8_t b[12];
    uint32_t v[3] = { (uint32_t)(uintptr_t)arg, (uint32_t)command, (uint32_t)index };
    for (int i = 0; i < 3; i++) { b[i * 4] = (uint8_t)v[i]; b[i * 4 + 1] = (uint8_t)(v[i] >> 8); b[i * 4 + 2] = (uint8_t)(v[i] >> 16); b[i * 4 + 3] = (uint8_t)(v[i] >> 24); }
    sh_request(SHQ_KPICK, b, sizeof b);
}

static uint32_t r32(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }

void wm_ev_kmenu(const uint8_t *p, uint32_t len)
{
    if (len < 72) return;
    uint32_t n = r32(p + 68);
    if (n > 40 || len < 72 + n * 76) return;
    km.serial = r32(p);
    strlcpy(km.title, (const char *)p + 20, sizeof km.title);
    memset(km.it, 0, sizeof km.it);
    for (uint32_t i = 0; i < n; i++) {
        const uint8_t *e = p + 72 + i * 76;
        strlcpy(km.lab[i], (const char *)e + 12, 64);
        km.it[i].label = km.lab[i][0] ? km.lab[i] : 0;
        km.it[i].command = (int)r32(e);
        km.it[i].flags = r32(e + 4);
        km.it[i].key_mods = (uint16_t)(e[8] | e[9] << 8);
        km.it[i].key_code = (uint16_t)(e[10] | e[11] << 8);
    }
    int x = gfx_lx((int)r32(p + 4)), y = gfx_lx((int)r32(p + 8)), mw = sh_lceil((int)r32(p + 12));
    ui_menu_popup_cb(x, y, km.it, (int)n, km.title, km_cb, (void *)(uintptr_t)km.serial, mw);
}

/* ------------------------------------------------------------------ toasts: sh_note.c */
/* the Simple desktop shows no technical notification (updates, drivers, builds, memory, Wi-Fi faults): the log has them */
int sh_simple_note_hidden(const char *title)
{
    static const char *const tech[] = { "Software", "Update", "DeviOS restarts", "Driver", "Build", "Safe start", "Out of memory",
                                        "Memory is low", "Wi-Fi", "Sound", "Recovery", "DeviBuilder", "Add-on", "Module", "Swap", 0 };
    if (!sh_simple_on || !title) return 0;
    for (int i = 0; tech[i]; i++) if (!strncasecmp(title, tech[i], strlen(tech[i]))) return 1;
    return 0;
}

void wm_ev_note(const uint8_t *p, uint32_t len)
{
    char t[64], b[256];
    if (len < 324) return;
    strlcpy(t, (const char *)p, sizeof t);
    strlcpy(b, (const char *)p + 64, sizeof b);
    if (sh_simple_note_hidden(t)) { ui_mk("ui: notify hidden (simple desktop)"); return; }
    int icon = (int)r32(p + 320);
    static uint32_t px[32 * 32];
    if (icon > 0 && len >= 324 + sizeof px) memcpy(px, p + 324, sizeof px);
    note_show(t, b, icon > 0 && len >= 324 + sizeof px ? px : 0, icon);
}

/* the shell's own ui_notify (the toolkit's) */
void ui_notify(const char *title, const char *body, int icon)
{
    ui_mk("ui: notify \"%s\"", title ? title : "");
    note_show(title, body, 0, icon);
}

/* scaling: the scale changed (dv_shell.c): Alt+Tab ends, the toasts go, the title bars are drawn again */
void wm_rescale(void)
{
    at_end(0);
    drag.kind = 0;
    tile_rescale();
    note_rescale();
    nh_close();
    wm_frames_theme();
}

void sh_wm_tick(void)
{
    tile_tick();                                /* wm-tiling: a drag that stays at an edge between two monitors */
    note_tick();
    wm_grab_sync();
}
