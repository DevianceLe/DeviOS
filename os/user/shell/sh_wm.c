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
 * "wm: alt+f4" ...), so the drive scripts read the same on both shells. */
#include "sh.h"

#define NFR 32

struct frame {
    uint32_t win;
    uint32_t *px;
    size_t bytes;
    int stride, rows;
    int hover, press;            /* title buttons: 1 close 2 max 3 min */
    /* what was drawn last */
    int d_ok, d_w, d_active, d_hover, d_press, d_max, d_mb, d_flags, d_icon;
    uint32_t d_rev;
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

static void wop(uint32_t win, int op, int x, int y, int w, int h)
{
    uint8_t b[24];
    uint32_t v[6] = { win, (uint32_t)op, (uint32_t)x, (uint32_t)y, (uint32_t)w, (uint32_t)h };
    for (int i = 0; i < 6; i++) { b[i * 4] = (uint8_t)v[i]; b[i * 4 + 1] = (uint8_t)(v[i] >> 8); b[i * 4 + 2] = (uint8_t)(v[i] >> 16); b[i * 4 + 3] = (uint8_t)(v[i] >> 24); }
    sh_request(SHQ_WOP, b, sizeof b);
}

static int title_buttons(const struct sh_win *w)
{
    if (w->flags & UI_WIN_FULLSCREEN) return 0;
    if (w->flags & UI_WIN_DIALOG) return (w->flags & UI_WIN_NO_CLOSE) ? 0 : 1;
    return (w->flags & UI_WIN_RESIZABLE) ? 3 : ((w->flags & UI_WIN_NO_TASKBAR) ? 1 : 2);
}

static void button_centre(const struct sh_win *w, int b, int *cx, int *cy)
{
    *cx = w->cw - 26 - (b - 1) * 30;
    *cy = UI_TITLE_H / 2;
}

static int button_at(const struct sh_win *w, int x, int y)
{
    int n = title_buttons(w);
    for (int b = 1; b <= 3 && b <= n; b++) {
        int bb = (n == 2 && b == 2) ? 3 : b, cx, cy;
        button_centre(w, b, &cx, &cy);
        if (x >= cx - 13 && x < cx + 13 && y >= cy - 13 && y < cy + 13) return bb;
    }
    return 0;
}

static ui_color title_c0(int active)
{
    if (!active) return ui_cur_theme.dark ? UI_HEX(0x142B29) : UI_HEX(0xDEF2F1);
    return ui_cur_theme.dark ? UI_HEX(0x084643) : UI_HEX(0x378D89);
}

static ui_color title_c1(int active)
{
    if (!active) return ui_cur_theme.dark ? UI_HEX(0x193433) : UI_HEX(0xE9F7F6);
    return ui_cur_theme.accent;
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
    im->px = f->px + (size_t)UI_TITLE_H * (size_t)f->stride + (size == 48 ? 16 : 0);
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
    int active = (w->state & SH_WIN_FOCUSED) != 0, W = w->cw;
    if (W > f->stride) W = f->stride;
    ui_gc gg, *g = &gg;
    gfx_gc_init(g, f->px, f->stride, W, UI_TITLE_H, 0);
    gfx_hgradient(g, 0, 0, W, UI_TITLE_H, title_c0(active), title_c1(active));
    if (active) ui_fill(g, 0, 0, W, UI_TITLE_H / 2, UI_ARGB(18, 255, 255, 255));
    ui_fill(g, 0, 0, W, 1, UI_ARGB(active ? 60 : 30, 255, 255, 255));
    ui_color tc = active ? UI_HEX(0xFFFFFF) : ui_color_of(UI_C_TEXT_DIM);
    int x = 14;
    f->d_app = sh_win_app(w);
    if (w->icon > 0) {
        sh_win_icon(g, w, 16, x, (UI_TITLE_H - 16) / 2);
        x += 24;
    }
    const struct font *fn = ui_font(UI_FONT_BOLD);
    int nb = title_buttons(w);
    struct ui_rect tb = { x, (UI_TITLE_H - fn->line_h) / 2, W - x - 16 - nb * 30, fn->line_h };
    ui_text_box(g, fn, tb, w->title, tc, UI_TEXT_ELLIPSIS);
    for (int b = 1; b <= nb; b++) {
        int kind = (nb == 2 && b == 2) ? 3 : b, cx, cy;
        button_centre(w, b, &cx, &cy);
        int hot = f->hover == kind, pressed = hot && f->press == kind;
        ui_color bg;
        if (hot) bg = kind == 1 ? UI_HEX(0xF0506E) : kind == 2 ? UI_HEX(0x34C3A0) : UI_HEX(0xF2B544);
        else bg = active ? UI_ARGB(70, 255, 255, 255) : (ui_cur_theme.dark ? UI_ARGB(40, 255, 255, 255) : UI_ARGB(40, 60, 30, 90));
        if (pressed) bg = gfx_lerp(bg, UI_HEX(0x000000), 50) | 0xFF000000u;
        gfx_circle(g, cx * 2, cy * 2, 18, bg);
        ui_color gc = hot ? UI_HEX(0x0C2526) : (active ? UI_ARGB(230, 255, 255, 255) : ui_color_of(UI_C_TEXT_DIM));
        if (kind == 1) {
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
    if (!w->mb_h) ui_fill(g, 0, UI_TITLE_H - 1, W, 1, ui_cur_theme.dark ? UI_ARGB(120, 0, 0, 0) : UI_ARGB(40, 40, 0, 80));
    f->d_ok = 1; f->d_w = w->cw; f->d_active = active; f->d_hover = f->hover; f->d_press = f->press;
    f->d_max = (w->state & SH_WIN_MAX) != 0; f->d_mb = w->mb_h; f->d_flags = (int)w->flags; f->d_icon = w->icon;
    f->d_rev = w->deco_rev;
    strlcpy(f->d_title, w->title, sizeof f->d_title);
    uint8_t b[12];
    uint32_t v[3] = { w->id, (uint32_t)w->cw, w->deco_rev ? w->deco_rev : 1 };
    for (int i = 0; i < 3; i++) { b[i * 4] = (uint8_t)v[i]; b[i * 4 + 1] = (uint8_t)(v[i] >> 8); b[i * 4 + 2] = (uint8_t)(v[i] >> 16); b[i * 4 + 3] = (uint8_t)(v[i] >> 24); }
    sh_request(SHQ_DECO, b, sizeof b);
}

static void frame_update(struct frame *f, const struct sh_win *w, int force)
{
    if (!f || !w || (w->flags & UI_WIN_FULLSCREEN)) return;
    int active = (w->state & SH_WIN_FOCUSED) != 0;
    if (!force && f->d_ok && f->d_w == w->cw && f->d_active == active && f->d_hover == f->hover && f->d_press == f->press &&
        f->d_max == ((w->state & SH_WIN_MAX) != 0) && f->d_mb == w->mb_h && f->d_flags == (int)w->flags &&
        f->d_icon == w->icon && f->d_app == sh_win_app(w) && f->d_rev == w->deco_rev && !strcmp(f->d_title, w->title)) return;
    frame_paint(f, w);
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

/* ------------------------------------------------------------------ the pointer on frames */
static struct { int kind; uint32_t win; int edges; struct ui_rect r0; int px, py, dx, dy; int unmax; } drag;

static void drag_begin(int kind, const struct sh_win *w, int edges, int sx, int sy)
{
    drag.kind = kind;
    drag.win = w->id;
    drag.edges = edges;
    drag.r0.x = w->x; drag.r0.y = w->y; drag.r0.w = w->cw; drag.r0.h = w->top + w->ch;
    drag.px = sx; drag.py = sy;
    drag.dx = sx - w->x; drag.dy = sy - w->y;
    drag.unmax = 0;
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
}

static void win_menu(struct sh_win *w, int x, int y)
{
    static struct ui_menu_item it[4];
    int nb = title_buttons(w), n = 0;
    if (nb >= 2 && !(w->flags & UI_WIN_DIALOG)) it[n++] = (struct ui_menu_item){ "Minimize", 1, 0, 0, 0, 0, 0 };
    if (nb == 3) it[n++] = (struct ui_menu_item){ (w->state & SH_WIN_MAX) ? "Restore" : "Maximize", 2, 0, 0, 0, 0, 0 };
    if (n) it[n++] = (struct ui_menu_item){ 0, 0, 0, 0, 0, 0, 0 };
    it[n++] = (struct ui_menu_item){ "Close", 3, 0, 0, (w->flags & UI_WIN_NO_CLOSE) ? UI_MI_DISABLED : 0, 0, 0 };
    sh_menu_popup(x, y, it, n, "Window", win_menu_cb, (void *)(uintptr_t)w->id, 180);
}

static void drag_motion(struct sh_win *w, int sx, int sy)
{
    if (drag.kind == 1) {
        if (drag.unmax) {                       /* unmaximised under the pointer: re-anchor once the size is known */
            if (w->state & SH_WIN_MAX) return;
            drag.unmax = 0;
            drag.dx = drag.px - w->x;
        }
        int nx = sx - drag.dx, ny = sy - drag.dy;
        if (ny < 0) ny = 0;
        if (ny > sh_work_h - 24) ny = sh_work_h - 24;
        if (w->state & SH_WIN_MAX) {
            wop(w->id, SH_WOP_UNMAX_AT, sx, ny, drag.dx, 0);
            drag.unmax = 1;
            drag.px = sx;
            return;
        }
        wop(w->id, SH_WOP_MOVE, nx, ny, 0, 0);
    } else if (drag.kind == 2) {
        int dx = sx - drag.px, dy = sy - drag.py;
        struct ui_rect r = drag.r0;
        if (drag.edges & 2) r.w += dx;
        if (drag.edges & 8) r.h += dy;
        if (drag.edges & 1) { int nw = r.w - dx; if (nw < w->min_w) nw = w->min_w; r.x += r.w - nw; r.w = nw; }
        if (drag.edges & 4) { int nh = r.h - dy; if (nh < w->min_h + w->top) nh = w->min_h + w->top; r.y += r.h - nh; r.h = nh; }
        wop(w->id, SH_WOP_GEOM, r.x, r.y, r.w, r.h);
    }
}

void wm_ev_winptr(uint32_t win, int part, int fx, int fy, int sx, int sy, uint32_t buttons, uint32_t changed, int clicks)
{
    struct sh_win *w = wm_shwin(win);
    if (!w) return;
    uint32_t down = changed & buttons, up = changed & ~buttons;
    int kind = part & 0xFF, edges = part >> 8;
    struct frame *f = frame_of(win);
    if (kind == 4) { frame_set_hover(win, 0); return; }
    if (kind == 5) {                            /* everything after a press on the frame */
        if (drag.kind && drag.win == win && !up) { drag_motion(w, sx, sy); return; }
        if (f && f->press && !up) { frame_set_hover(win, button_at(w, fx, fy) == f->press ? f->press : 0); return; }
        if (!(up & INPUT_BTN_LEFT)) return;
        if (drag.kind && drag.win == win) {
            int k = drag.kind;
            drag.kind = 0;
            ui_mk("wm: %s \"%s\" from %d,%d,%d,%d to %d,%d,%d,%d", k == 1 ? "moved" : "resized", sh_log_title(w),
                  drag.r0.x, drag.r0.y, drag.r0.w, drag.r0.h, w->x, w->y, w->cw, w->top + w->ch);
            wop(win, SH_WOP_LOG, 0, 0, 0, 0);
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
    if (!down) {                                /* hovering */
        frame_set_hover(win, kind == 1 ? button_at(w, fx, fy) : 0);
        return;
    }
    wop(win, SH_WOP_FOCUS, 0, 0, 0, 0);         /* a press: focus and raise */
    if (kind == 3) return;
    if (down & INPUT_BTN_RIGHT) {
        if (kind == 1) win_menu(w, sx, sy);
        return;
    }
    if (!(down & INPUT_BTN_LEFT)) return;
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
    drag_begin(1, w, 0, sx, sy);
    ui_mk("wm: titlebar \"%s\"", sh_log_title(w));
}

/* ------------------------------------------------------------------ the window list changed */
static uint32_t focus_asked;

void wm_ev_wins(void)
{
    for (int i = 0; i < NFR; i++)               /* the title bars of windows that went */
        if (frs[i].px && !wm_shwin(frs[i].win)) frame_drop(&frs[i]);
    if (drag.kind && !wm_shwin(drag.win)) drag.kind = 0;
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
    ui_fill_round(&g, 0, 0, W, H, 18, ui_cur_theme.dark ? UI_ARGB(235, 0x10, 0x27, 0x26) : UI_ARGB(240, 0xFA, 0xF7, 0xFF));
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
    case 4: if (w) wop(w->id, SH_WOP_MAX, !(w->state & SH_WIN_MAX), 0, 0, 0); break;
    case 5:
        if (w && (w->state & SH_WIN_MAX)) wop(w->id, SH_WOP_MAX, 0, 0, 0, 0);
        else if (w) wop(w->id, SH_WOP_MIN, 0, 0, 0, 0);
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
    int x = (int)r32(p + 4), y = (int)r32(p + 8), mw = (int)r32(p + 12);
    ui_menu_popup_cb(x, y, km.it, (int)n, km.title, km_cb, (void *)(uintptr_t)km.serial, mw);
}

/* ------------------------------------------------------------------ toasts (ui_dialog.c's) */
#define TOAST_MAX 4
#define TOAST_W 380
static struct toast { struct ui_layer *L; uint64_t until; int h; } toasts[TOAST_MAX];

static void toast_layout(void)
{
    int y = sh_work_h - 16, uh = sh_tray.upd_toast_h;
    if (uh) y -= uh + 12;
    for (int i = 0; i < TOAST_MAX; i++) {
        struct toast *t = &toasts[i];
        if (!t->L) continue;
        y -= t->h;
        if (t->L->y != y) wm_layer_move(t->L, sh_scr_w - TOAST_W - 16, y);
        y -= 12;
    }
}

static void toast_show(const char *title, const char *body, const uint32_t *icon32, int icon)
{
    struct toast *t = 0;
    for (int i = 0; i < TOAST_MAX; i++) if (!toasts[i].L) { t = &toasts[i]; break; }
    if (!t) {
        wm_layer_free(toasts[0].L);
        memmove(&toasts[0], &toasts[1], sizeof toasts[0] * (TOAST_MAX - 1));
        t = &toasts[TOAST_MAX - 1];
        memset(t, 0, sizeof *t);
    }
    int has_icon = icon32 || (icon > 0 && icon < UI_ICON_DYN);
    const struct font *fb = ui_font(UI_FONT_BOLD), *fs = ui_font(UI_FONT_BODY);
    int tx = has_icon ? 64 : 20, tw = TOAST_W - tx - 20;
    struct ui_rect m = { 0, 0, tw, 0 };
    int bh = body && *body ? ui_text_box(0, fs, m, body, 0, UI_TEXT_WRAP) : 0;
    if (bh > fs->line_h * 4) bh = fs->line_h * 4;
    int h = 16 + fb->line_h + (bh ? 4 + bh : 0) + 16;
    if (h < 72) h = 72;
    struct ui_layer *L = wm_layer_new(LK_TOAST, sh_scr_w - TOAST_W - 16, 0, TOAST_W, h, 0);
    if (!L) return;
    t->L = L;
    t->h = h;
    t->until = wm_now() + 5000;
    ui_gc g;
    wm_layer_gc(L, &g);
    ui_fill(&g, 0, 0, TOAST_W, h, ui_cur_theme.dark ? UI_HEX(0x193634) : UI_HEX(0xFFFFFF));
    ui_fill(&g, 0, 0, 4, h, ui_cur_theme.accent);
    ui_frame_round(&g, 0, 0, TOAST_W, h, 12, 1, ui_color_of(UI_C_BORDER));
    if (icon32) {
        struct image im = { 0 };
        im.px = (uint32_t *)icon32; im.w = im.h = im.stride = 32; im.has_alpha = 1;
        ui_image_scaled(&g, 20, (h - 32) / 2, 32, 32, &im);
    } else if (has_icon) ui_icon(&g, icon, 32, 20, (h - 32) / 2);
    ui_text(&g, fb, tx, 16, title ? title : "", -1, ui_color_of(UI_C_TEXT));
    if (bh) {
        struct ui_rect b = { tx, 16 + fb->line_h + 4, tw, bh };
        ui_push(&g, 0, 0, TOAST_W, b.y + bh);
        ui_text_box(&g, fs, b, body, ui_color_of(UI_C_TEXT_DIM), UI_TEXT_WRAP);
        ui_pop(&g);
    }
    L->radius = 12;
    L->shadow = GFX_SH_SMALL;
    toast_layout();
    L->visible = 1;
    struct ui_rect to = { L->x, L->y, TOAST_W, h }, from = { L->x + 60, L->y, TOAST_W, h };
    wm_layer_animate(L, AN_SLIDE, wm_anim_ms(250), from, to, 0, 256, 0);
}

void wm_ev_note(const uint8_t *p, uint32_t len)
{
    char t[64], b[256];
    if (len < 324) return;
    strlcpy(t, (const char *)p, sizeof t);
    strlcpy(b, (const char *)p + 64, sizeof b);
    int icon = (int)r32(p + 320);
    static uint32_t px[32 * 32];
    if (icon > 0 && len >= 324 + sizeof px) memcpy(px, p + 324, sizeof px);
    toast_show(t, b, icon > 0 && len >= 324 + sizeof px ? px : 0, icon);
}

/* the shell's own ui_notify (the toolkit's) */
void ui_notify(const char *title, const char *body, int icon)
{
    ui_mk("ui: notify \"%s\"", title ? title : "");
    toast_show(title, body, 0, icon);
}

static void toast_gone(struct ui_layer *l) { (void)l; }

void sh_wm_tick(void)
{
    uint64_t now = wm_now();
    int any = 0;
    for (int i = 0; i < TOAST_MAX; i++) {
        struct toast *t = &toasts[i];
        if (!t->L || now < t->until) continue;
        struct ui_layer *l = t->L;
        t->L = 0;
        struct ui_rect from = { l->x, l->y, l->w, l->h }, to = { l->x + 60, l->y, l->w, l->h };
        wm_layer_animate(l, AN_FADE_OUT, wm_anim_ms(200), from, to, 256, 0, toast_gone);
        any = 1;
    }
    if (any) {                                  /* close the gaps */
        struct toast c[TOAST_MAX];
        int k = 0;
        for (int i = 0; i < TOAST_MAX; i++) if (toasts[i].L) c[k++] = toasts[i];
        memset(toasts, 0, sizeof toasts);
        memcpy(toasts, c, sizeof c[0] * (size_t)k);
        toast_layout();
    }
    static int uh;
    if (uh != sh_tray.upd_toast_h) { uh = sh_tray.upd_toast_h; toast_layout(); }
    wm_grab_sync();
}
