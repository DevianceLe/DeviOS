/* screenshot.c -- the Screenshot app (dv-screenshot; docs/screenshots.md): pictures of the screen from the Start menu,
 * and the ones already taken, to look at, crop, open and delete.
 *
 * dv-compositor takes the pictures (user/comp/comp_shot.c: it has the finished frame of every monitor and writes
 * ~/Pictures/Screenshots/screenshot-YYYYMMDD-HHMMSS.png).  This app asks for one on its socket /run/dv-lock (la_ask:
 * "shot", "shot screen", "shot window"), as the Print Screen keys do, and waits for the new file in that folder:
 *   Whole desktop   every monitor in one picture (Print Screen)
 *   This screen     the monitor the pointer is on when it is taken (Shift+Print Screen)
 *   Window          the window in use when it is taken (Alt+Print Screen): pick a delay, then click that window
 *   Area            the monitor the pointer is on; that picture then fills the window and a drag picks the part to
 *                   keep (Enter keeps the part in place of the whole picture, Esc throws the whole one away)
 * with no delay or 3, 5 or 10 seconds.  The window goes down to the taskbar first, so it is not in the picture.  When
 * the file is there a new window opens with it and the minimised one closes: a program cannot bring its own
 * minimised window back (no activation protocol), and a new toplevel comes up in front with the focus.
 * The list is every PNG of that folder, newest first: Open (the Image Viewer, by the extension), Crop (the same drag;
 * the part is saved beside the picture as NAME-crop.png), Show in Files, Delete (asks first).
 *   dv-screenshot --take desktop|screen|window|area [--delay S]    takes one at the start (for a key or a script)
 * Markers: "screenshot: asked (what) delay N s", "screenshot: came WxH in N ms", "screenshot: not taken (what): why",
 * "screenshot: area WxH saved", "screenshot: deleted one". */
#include "ui_priv.h"
#include "image.h"
#include "input.h"
#include "dvsys.h"
#include "../login/login_auth.h"

uint8_t *app_kit_png(const uint32_t *px, int stride, int w, int h, int alpha, size_t *len);   /* apps/appkit/kit/app_png.c */

enum { C_WHAT = 1, C_DELAY, C_TAKE, C_LIST, C_OPEN, C_CROP, C_FOLDER, C_DELETE, C_SAVE, C_CANCEL, C_ASK_DELETE };
enum { T_SHOOT = 1, T_POLL, T_START };
enum { W_DESKTOP, W_SCREEN, W_WINDOW, W_AREA, W_COUNT };
enum { WIN_W = 820, WIN_H = 540, MIN_W = 740, MIN_H = 420, M = 16, ROW = 32, GAP = 10, LIST_W = 250, TOP_H = 92, CAP_H = 26 };
enum { MAXSCAN = 2048,          /* files looked at in the folder */
       NEWEST = 16,             /* a new picture is among the newest this many */
       SHOT_WAIT = 700,         /* ms for the window to be off the screen (the minimise animation is 220) */
       POLL_MS = 120,
       CAME_MS = 12000 };       /* the longest wait for the file */

static const char *const what_items[W_COUNT] = { "Whole desktop", "This screen", "Window", "Area" };
static const char *const what_word[W_COUNT] = { "shot", "shot screen", "shot window", "shot screen" };
static const char *const what_log[W_COUNT] = { "desktop", "screen", "window", "area" };
static const char *const what_hint[W_COUNT] = {
    "Every monitor in one picture.  Print Screen does the same anywhere.",
    "The monitor the pointer is on when it is taken.  Shift+Print Screen anywhere.",
    "The window in use when it is taken: pick a delay, then click that window.  Alt+Print Screen anywhere.",
    "The monitor the pointer is on; then you drag over the part you want to keep.",
};
static const char *const delay_items[] = { "No delay", "3 seconds", "5 seconds", "10 seconds" };
static const int delay_secs[] = { 0, 3, 5, 10 };

struct shot { char name[64]; int64_t mtime; uint64_t size; };
static struct shot shots[MAXSCAN];      /* the folder, newest first (scan) */
static int nshots;
static char before[MAXSCAN][64];        /* the names there before a picture was asked for */
static int nbefore;

static ui_window *win;                  /* the window; a new one after each picture */
static ui_widget *what_dd, *delay_dd, *take_b, *hint_l, *list, *view;
static ui_widget *open_b, *crop_b, *folder_b, *delete_b, *save_b, *cancel_b;
static int what_sel, delay_sel, start_delay;
static char dir[VFS_PATH_MAX];          /* HOME/Pictures/Screenshots */
static char hint[200];
static char shown[64];                  /* the picture in the view ("": none) */
static struct image pic;                /* its pixels (pic.px 0: none) */
static char pic_why[120];               /* why it can't be shown */
static struct image fit;                /* pic scaled to the view, in screen pixels */
static int fit_w, fit_h;

static struct {
    int on, temp, maxed;                /* temp: an Area picture, replaced by the part or thrown away */
    int drag, have;                     /* a drag runs; a part is chosen */
    int x0, y0, x1, y1;                 /* in the picture's pixels */
} crop;

static struct {
    int busy, what;
    uint64_t asked;                     /* clock_ms() of the ask */
} tk;

/* ------------------------------------------------------------------ the folder */
static void path_of(char *out, size_t cap, const char *name) { ksnprintf(out, cap, "%s/%s", dir, name); }

static int is_png(const char *n)
{
    size_t l = strlen(n);
    if (n[0] == '.' || l < 5 || l >= sizeof shots[0].name) return 0;
    const char *e = n + l - 4;
    return e[0] == '.' && (e[1] | 0x20) == 'p' && (e[2] | 0x20) == 'n' && (e[3] | 0x20) == 'g';
}

static int newest_first(const void *a, const void *b)
{
    const struct shot *x = a, *y = b;
    if (x->mtime != y->mtime) return x->mtime > y->mtime ? -1 : 1;
    return -strcmp(x->name, y->name);
}

/* the folder's PNGs, newest first: 0, or -errno (-ENOENT before the first picture) */
static int scan(void)
{
    struct vfs_dirent de;
    struct vfs_stat st;
    char p[VFS_PATH_MAX];
    int err = 0;
    nshots = 0;
    vfs_file *d = vfs_open(dir, O_RDONLY | O_DIRECTORY, 0, &err);
    if (!d) return err ? err : -ENOENT;
    while (nshots < MAXSCAN && vfs_readdir(d, &de) > 0) {
        if (!is_png(de.name)) continue;
        path_of(p, sizeof p, de.name);
        if (vfs_stat(p, &st) || !S_ISREG(st.mode)) continue;
        strlcpy(shots[nshots].name, de.name, sizeof shots[nshots].name);
        shots[nshots].mtime = st.mtime;
        shots[nshots].size = st.size;
        nshots++;
    }
    vfs_close(d);
    kqsort(shots, (size_t)nshots, sizeof shots[0], newest_first);
    return 0;
}

static int index_of(const char *name)
{
    for (int i = 0; i < nshots; i++)
        if (!strcmp(shots[i].name, name)) return i;
    return -1;
}

/* ------------------------------------------------------------------ the window's parts */
static void set_hint(const char *s)
{
    if (s != hint) strlcpy(hint, s, sizeof hint);
    if (hint_l) ui_widget_set_text(hint_l, hint);
}

static void redraw(void) { if (view) ui_canvas_invalidate(view, 0, 0, -1, -1); }

static void buttons(void)
{
    int has = pic.px != 0;
    ui_widget_show(open_b, !crop.on);
    ui_widget_show(crop_b, !crop.on);
    ui_widget_show(folder_b, !crop.on);
    ui_widget_show(delete_b, !crop.on);
    ui_widget_show(save_b, crop.on);
    ui_widget_show(cancel_b, crop.on);
    ui_widget_enable(open_b, has);
    ui_widget_enable(crop_b, has);
    ui_widget_enable(delete_b, shown[0] != 0);
    ui_widget_enable(save_b, crop.have);
    ui_widget_enable(list, !crop.on);
    ui_widget_enable(what_dd, !crop.on);
    ui_widget_enable(delay_dd, !crop.on);
    ui_widget_enable(take_b, !crop.on && !tk.busy);
    ui_button_set_style(take_b, crop.on ? 0 : UI_BUTTON_DEFAULT);
    ui_button_set_style(save_b, crop.on ? UI_BUTTON_DEFAULT : 0);
}

static void unload(void)
{
    image_free(&pic);
    image_free(&fit);
    memset(&pic, 0, sizeof pic);
    memset(&fit, 0, sizeof fit);
    fit_w = fit_h = 0;
    shown[0] = 0;
    pic_why[0] = 0;
}

/* the view shows that picture (0: none) */
static void show_pic(const char *name)
{
    char p[VFS_PATH_MAX];
    if (name && pic.px && !strcmp(name, shown)) { buttons(); redraw(); return; }
    unload();
    if (name) {
        strlcpy(shown, name, sizeof shown);
        path_of(p, sizeof p, name);
        int e = image_load(p, &pic);
        if (e) {
            memset(&pic, 0, sizeof pic);
            ksnprintf(pic_why, sizeof pic_why, "This picture can't be shown: %s", kstrerror(e));
        }
    }
    buttons();
    redraw();
}

/* a row of the list: "Today, 14:15:00" for the compositor's screenshot-YYYYMMDD-HHMMSS[-2|-crop].png (the time it
 * was taken, which a crop in place does not change), with what follows the time; any other name as it is */
static void row_text(char *out, size_t cap, const char *name, const struct clock_tm *today)
{
    static const char *const mon[] = { "Jan", "Feb", "Mar", "Apr", "May", "Jun", "Jul", "Aug", "Sep", "Oct", "Nov", "Dec" };
    const char *s = name + 11;
    size_t l = strlen(name);
    int ok = !strncmp(name, "screenshot-", 11) && l >= 30 && s[8] == '-';
    for (int i = 0; ok && i < 15; i++) ok = i == 8 || (s[i] >= '0' && s[i] <= '9');
    if (!ok) { strlcpy(out, name, cap); return; }
    int y = (int)kstrtol(s, 0, 10) / 10000, mo = (s[4] - '0') * 10 + s[5] - '0', d = (s[6] - '0') * 10 + s[7] - '0';
    if (mo < 1 || mo > 12) { strlcpy(out, name, cap); return; }
    char day[24], more[40];
    if (today && y == today->year && mo == today->mon && d == today->mday) strlcpy(day, "Today", sizeof day);
    else if (today && y == today->year) ksnprintf(day, sizeof day, "%s %d", mon[mo - 1], d);
    else ksnprintf(day, sizeof day, "%s %d %d", mon[mo - 1], d, y);
    strlcpy(more, s + 15, sizeof more);              /* "-2.png", "-crop.png", ".png" */
    size_t ml = strlen(more);
    if (ml >= 4) more[ml - 4] = 0;
    for (char *c = more; *c; c++) if (*c == '-') *c = ' ';
    ksnprintf(out, cap, "%s, %c%c:%c%c:%c%c%s", day, s[9], s[10], s[11], s[12], s[13], s[14], more);
}

/* the list again from the folder, with that name selected (0 or gone: the row `at`, else the newest) */
static void refill(const char *name, int at)
{
    char keep[64], row[96];
    struct clock_tm today;
    strlcpy(keep, name ? name : "", sizeof keep);
    clock_localtime(clock_time(), &today);
    scan();
    ui_list_clear(list);
    for (int i = 0; i < nshots; i++) {
        row_text(row, sizeof row, shots[i].name, &today);
        ui_list_add(list, row, UI_ICON_IMAGE);
    }
    int i = keep[0] ? index_of(keep) : -1;
    if (i < 0) i = at < nshots ? at : nshots - 1;
    if (i < 0 && nshots) i = 0;
    if (i >= 0) ui_list_select(list, i);
    show_pic(i >= 0 ? shots[i].name : 0);
}

/* ------------------------------------------------------------------ the view: the picture, and the drag of Crop/Area */
/* where the picture lies in the view (logical pixels): no larger than it is, in the middle */
static void place(int *ox, int *oy, int *dw, int *dh)
{
    int vw, vh;
    ui_canvas_size(view, &vw, &vh);
    int aw = vw - 2 * GAP, ah = vh - 2 * GAP - (crop.on ? 0 : CAP_H);
    if (aw < 16) aw = 16;
    if (ah < 16) ah = 16;
    int w = pic.w, h = pic.h;
    if (w > aw) { h = (int)((int64_t)h * aw / w); w = aw; }
    if (h > ah) { w = (int)((int64_t)w * ah / h); h = ah; }
    if (w < 1) w = 1;
    if (h < 1) h = 1;
    *dw = w;
    *dh = h;
    *ox = (vw - w) / 2;
    *oy = GAP + (ah - h) / 2;
}

/* the picture at the view's size in screen pixels, made once for each size (bilinear each paint would be slow) */
static const struct image *fitted(int dw, int dh)
{
    int sw = dw * ui_scale() / 100, sh = dh * ui_scale() / 100;
    if (sw == pic.w && sh == pic.h) return &pic;
    if (fit.px && fit_w == sw && fit_h == sh) return &fit;
    image_free(&fit);
    memset(&fit, 0, sizeof fit);
    fit_w = fit_h = 0;
    if (image_scale(&pic, sw, sh, &fit)) { memset(&fit, 0, sizeof fit); return &pic; }
    fit_w = sw;
    fit_h = sh;
    return &fit;
}

static int to_pic(int v, int d, int full)          /* a view offset into the picture's pixels, clamped */
{
    long p = (long)v * full / d;
    return p < 0 ? 0 : p > full ? full : (int)p;
}
static int to_view(int p, int d, int full) { return (int)((long)p * d / full); }

static void part(int *x, int *y, int *w, int *h)    /* the chosen part, in the picture's pixels */
{
    *x = crop.x0 < crop.x1 ? crop.x0 : crop.x1;
    *y = crop.y0 < crop.y1 ? crop.y0 : crop.y1;
    *w = (crop.x0 < crop.x1 ? crop.x1 : crop.x0) - *x;
    *h = (crop.y0 < crop.y1 ? crop.y1 : crop.y0) - *y;
}

static void size_text(char *b, size_t cap, uint64_t bytes)
{
    if (bytes < 10u * 1024 * 1024) ksnprintf(b, cap, "%u KB", (unsigned)((bytes + 1023) / 1024));
    else ksnprintf(b, cap, "%u.%u MB", (unsigned)(bytes / (1024 * 1024)), (unsigned)(bytes % (1024 * 1024) * 10 / (1024 * 1024)));
}

static void paint_view(ui_gc *g)
{
    int vw, vh;
    ui_canvas_size(view, &vw, &vh);
    ui_fill(g, 0, 0, vw, vh, ui_tint(UI_T_DEEP));
    const struct font *body = ui_font(UI_FONT_BODY), *small = ui_font(UI_FONT_SMALL);
    if (!pic.px) {
        const char *big = pic_why[0] ? pic_why : nshots ? "Pick a screenshot in the list" : "No screenshots yet";
        const char *more = pic_why[0] || nshots ? "" : "Take one with the button above, or press Print Screen anywhere.";
        struct ui_rect b = { GAP, vh / 2 - 34, vw - 2 * GAP, 28 };
        ui_text_box(g, ui_font(UI_FONT_BOLD), b, big, ui_color_of(UI_C_TEXT), UI_ALIGN_CENTER | UI_TEXT_ELLIPSIS);
        b.y += 32;
        b.h = 48;
        ui_text_box(g, body, b, more, ui_color_of(UI_C_TEXT_DIM), UI_ALIGN_CENTER | UI_TEXT_WRAP);
        return;
    }
    int ox, oy, dw, dh;
    place(&ox, &oy, &dw, &dh);
    ui_image_scaled(g, ox, oy, dw, dh, fitted(dw, dh));
    ui_frame(g, ox - 1, oy - 1, dw + 2, dh + 2, 1, ui_color_of(UI_C_BORDER));
    if (!crop.on) {                                  /* the caption: the file, its size in pixels and bytes */
        char cap[160], sz[24] = "";
        int i = index_of(shown);
        if (i >= 0) size_text(sz, sizeof sz, shots[i].size);
        ksnprintf(cap, sizeof cap, "%s   \xC2\xB7   %d \xC3\x97 %d   \xC2\xB7   %s", shown, pic.w, pic.h, sz);
        struct ui_rect b = { GAP, oy + dh + 6, vw - 2 * GAP, CAP_H - 6 };
        ui_text_box(g, small, b, cap, ui_color_of(UI_C_TEXT_DIM), UI_ALIGN_CENTER | UI_TEXT_ELLIPSIS);
        return;
    }
    ui_color dim = (ui_color)0x99000000u;
    if (!crop.have && !crop.drag) { ui_fill(g, ox, oy, dw, dh, (ui_color)0x55000000u); return; }
    int x, y, w, h;
    part(&x, &y, &w, &h);
    int sx = ox + to_view(x, dw, pic.w), sy = oy + to_view(y, dh, pic.h);
    int ex = ox + to_view(x + w, dw, pic.w), ey = oy + to_view(y + h, dh, pic.h);
    ui_fill(g, ox, oy, dw, sy - oy, dim);            /* around the part: above, below, left, right */
    ui_fill(g, ox, ey, dw, oy + dh - ey, dim);
    ui_fill(g, ox, sy, sx - ox, ey - sy, dim);
    ui_fill(g, ex, sy, ox + dw - ex, ey - sy, dim);
    ui_frame(g, sx - 1, sy - 1, ex - sx + 2, ey - sy + 2, 2, ui_color_of(UI_C_ACCENT));
    char b[40];
    ksnprintf(b, sizeof b, "%d \xC3\x97 %d", w, h);
    int tw = ui_text_width(small, b, -1) + 12, th = ui_font_height(small) + 6;
    int bx = sx, by = sy - th - 4;
    if (by < oy) by = ey + 4 + th <= oy + dh ? ey + 4 : sy + 4;
    if (bx + tw > ox + dw) bx = ox + dw - tw;
    if (bx < ox) bx = ox;
    ui_fill_round(g, bx, by, tw, th, 6, (ui_color)0xCC000000u);
    ui_text(g, small, bx + 6, by + 3, b, -1, UI_HEX(0xFFFFFF));
}

/* ------------------------------------------------------------------ Crop and Area */
static void crop_begin(int temp)
{
    if (!pic.px) return;
    memset(&crop, 0, sizeof crop);
    crop.on = 1;
    crop.temp = temp;
    struct ui_window *sw = wm_win(win);
    crop.maxed = sw && !sw->maximized;               /* the larger the picture, the finer the drag; */
    if (crop.maxed) ui_window_maximize(win, 1);      /* back to its size at the end only if we maximised it */
    ui_window_set_cursor(win, UI_CURSOR_CROSS);
    ui_widget_focus(view);
    set_hint(temp ? "Drag over the part you want to keep.  Enter keeps it; Esc throws this picture away."
                  : "Drag over the part you want.  Enter saves it beside the picture as a new file; Esc stops.");
    buttons();
    redraw();
}

static void crop_end(void)
{
    if (crop.maxed) ui_window_maximize(win, 0);
    memset(&crop, 0, sizeof crop);
    ui_window_set_cursor(win, UI_CURSOR_ARROW);
    buttons();
    redraw();
}

static void crop_cancel(void)
{
    char p[VFS_PATH_MAX];
    int temp = crop.temp;
    crop_end();
    if (temp && shown[0]) {                          /* an Area picture: the whole screen was not wanted */
        path_of(p, sizeof p, shown);
        vfs_unlink(p);
        unload();
        refill(0, 0);
        set_hint("No picture kept.");
        return;
    }
    set_hint(what_hint[what_sel]);
}

/* NAME-crop.png beside NAME.png (-crop-2 ... when there is one) */
static void crop_name(char *out, size_t cap)
{
    char base[48], p[VFS_PATH_MAX];
    struct vfs_stat st;
    strlcpy(base, shown, sizeof base);
    size_t l = strlen(base);
    if (l > 4 && is_png(base)) base[l - 4] = 0;
    ksnprintf(out, cap, "%s-crop.png", base);
    path_of(p, sizeof p, out);
    for (int k = 2; k < 100 && !vfs_stat(p, &st); k++) {
        ksnprintf(out, cap, "%s-crop-%d.png", base, k);
        path_of(p, sizeof p, out);
    }
}

static void crop_save(void)
{
    int x, y, w, h;
    char name[64], p[VFS_PATH_MAX], b[200];
    if (!crop.on || !pic.px) return;
    part(&x, &y, &w, &h);
    if (!crop.have || w < 2 || h < 2) { set_hint("Drag over the part you want first."); return; }
    size_t n = 0;
    uint8_t *png = app_kit_png(pic.px + (size_t)y * (size_t)pic.stride + (size_t)x, pic.stride, w, h, 0, &n);
    if (!png) { set_hint("Not saved: there is not enough memory."); return; }
    if (crop.temp) strlcpy(name, shown, sizeof name);    /* the part takes the whole screen's place */
    else crop_name(name, sizeof name);
    path_of(p, sizeof p, name);
    int e = vfs_write_all(p, png, n);
    kmfree(png);
    if (e) {
        ksnprintf(b, sizeof b, "Not saved: %s", kstrerror(e));
        set_hint(b);
        return;
    }
    klog(KLOG_INFO, "screenshot: area %dx%d saved", w, h);
    crop_end();
    unload();
    refill(name, 0);
    ksnprintf(b, sizeof b, "Saved as %s in Pictures > Screenshots.", name);
    set_hint(b);
}

static int view_event(const struct ui_event *ev)
{
    if (ev->type == UI_EV_PAINT) { paint_view(ev->paint.gc); return 1; }
    if (ev->type == UI_EV_KEY && ev->key.down && crop.on) {
        if (ev->key.code == KEY_ESC) { crop_cancel(); return 1; }
        if (ev->key.code == KEY_ENTER) { crop_save(); return 1; }
        return 0;
    }
    if (!pic.px) return 0;
    if (!crop.on) {
        if (ev->type == UI_EV_MOUSE_DOWN && ev->mouse.button == INPUT_BTN_LEFT && ev->mouse.clicks == 2) {
            char p[VFS_PATH_MAX];
            path_of(p, sizeof p, shown);
            ui_open_path(p);
            return 1;
        }
        return 0;
    }
    int ox, oy, dw, dh, x, y, w, h;
    place(&ox, &oy, &dw, &dh);
    if (ev->type == UI_EV_MOUSE_DOWN && ev->mouse.button == INPUT_BTN_LEFT) {
        crop.drag = 1;
        crop.have = 0;
        crop.x0 = crop.x1 = to_pic(ev->mouse.x - ox, dw, pic.w);
        crop.y0 = crop.y1 = to_pic(ev->mouse.y - oy, dh, pic.h);
        buttons();
        redraw();
        return 1;
    }
    if (ev->type == UI_EV_MOUSE_MOVE && crop.drag) {
        crop.x1 = to_pic(ev->mouse.x - ox, dw, pic.w);
        crop.y1 = to_pic(ev->mouse.y - oy, dh, pic.h);
        part(&x, &y, &w, &h);
        crop.have = w >= 2 && h >= 2;
        redraw();
        return 1;
    }
    if (ev->type == UI_EV_MOUSE_UP && crop.drag && ev->mouse.button == INPUT_BTN_LEFT) {
        crop.drag = 0;
        part(&x, &y, &w, &h);
        crop.have = w >= 4 && h >= 4;
        if (crop.have) {
            char b[120];
            ksnprintf(b, sizeof b, "%d \xC3\x97 %d chosen.  Enter or Save area keeps it; a new drag chooses again.", w, h);
            set_hint(b);
        }
        buttons();
        redraw();
        return 1;
    }
    return 0;
}

/* ------------------------------------------------------------------ taking one */
static void make_window(void);

/* a new window in place of the minimised one (comes up in front, with the focus) */
static void reopen(void)
{
    ui_window *old = win;
    make_window();
    if (old && win != old && ui_window_alive(old)) ui_window_close(old);
}

static void take_fail(const char *why)
{
    klog(KLOG_INFO, "screenshot: not taken (%s): %s", what_log[tk.what], why);
    memset(&tk, 0, sizeof tk);
    reopen();
    char b[200];
    ksnprintf(b, sizeof b, "No screenshot: %s", why);
    set_hint(b);
}

static void take_start(int what, int delay)
{
    if (tk.busy || what < 0 || what >= W_COUNT) return;
    if (crop.on) crop_cancel();
    scan();
    for (nbefore = 0; nbefore < nshots; nbefore++) strlcpy(before[nbefore], shots[nbefore].name, sizeof before[0]);
    memset(&tk, 0, sizeof tk);
    tk.busy = 1;
    tk.what = what;
    if (delay < 0) delay = 0;
    if (delay > 60) delay = 60;
    klog(KLOG_INFO, "screenshot: asked (%s) delay %d s", what_log[what], delay);
    buttons();
    struct ui_window *w = wm_win(win);
    if (w) wm_minimize(w);                           /* out of the picture */
    ui_timer_start(win, T_SHOOT, SHOT_WAIT + (uint32_t)delay * 1000, 0);
}

static void shoot(void)
{
    int r = la_ask(what_word[tk.what]);
    if (r) {
        char b[120];
        ksnprintf(b, sizeof b, "the desktop did not answer (%s).", kstrerror(r));
        take_fail(b);
        return;
    }
    tk.asked = clock_ms();
    ui_timer_start(win, T_POLL, POLL_MS, 1);
}

/* the name of a picture that came since the ask (0: none yet); among the newest, since it is new */
static const char *came(void)
{
    scan();
    for (int i = 0; i < nshots && i < NEWEST; i++) {
        int old = 0;
        for (int k = 0; k < nbefore && !old; k++) old = !strcmp(before[k], shots[i].name);
        if (!old) return shots[i].name;
    }
    return 0;
}

static void poll_came(void)
{
    const char *n = came();
    if (n) {
        char name[64], p[VFS_PATH_MAX];
        struct image im;
        strlcpy(name, n, sizeof name);
        path_of(p, sizeof p, name);
        memset(&im, 0, sizeof im);
        if (!image_load(p, &im)) {                   /* whole (vfs_write_all writes a temporary name, then renames) */
            int what = tk.what;
            klog(KLOG_INFO, "screenshot: came %dx%d in %u ms", im.w, im.h, (unsigned)(clock_ms() - tk.asked));
            memset(&tk, 0, sizeof tk);
            unload();
            pic = im;                                /* the new window shows it without loading it again */
            strlcpy(shown, name, sizeof shown);
            reopen();
            if (what == W_AREA) { crop_begin(1); return; }
            char b[200];
            ksnprintf(b, sizeof b, "Saved as %s in Pictures > Screenshots.", name);
            set_hint(b);
            return;
        }
    }
    if (clock_ms() - tk.asked > CAME_MS)
        take_fail("no picture came.  The screen may be locked or off, or the last one is still being saved.");
}

/* ------------------------------------------------------------------ the window */
static void ask_delete(void)
{
    static const char *const answers[] = { "Delete", "Cancel" };
    char b[200];
    if (!shown[0]) return;
    ksnprintf(b, sizeof b, "Delete %s?  It can't be brought back.", shown);
    ui_message_box(win, "Delete screenshot", b, UI_ICON_QUESTION, answers, 2, C_ASK_DELETE);
}

static void delete_shown(void)
{
    char p[VFS_PATH_MAX], b[200];
    if (!shown[0]) return;
    path_of(p, sizeof p, shown);
    int e = vfs_unlink(p);
    if (e) {
        ksnprintf(b, sizeof b, "Not deleted: %s", kstrerror(e));
        set_hint(b);
        return;
    }
    klog(KLOG_INFO, "screenshot: deleted one");
    ksnprintf(b, sizeof b, "%s deleted.", shown);
    int at = index_of(shown);
    unload();
    refill(0, at < 0 ? 0 : at);
    set_hint(b);
}

static void open_shown(void)
{
    char p[VFS_PATH_MAX];
    if (!shown[0]) return;
    path_of(p, sizeof p, shown);
    if (ui_open_path(p)) set_hint("No program here opens PNG pictures.");
}

static int on_event(const struct ui_event *ev)
{
    if (ev->win != win) return 0;                    /* the minimised one, closing */
    switch (ev->type) {
    case UI_EV_TIMER:
        if (ev->timer.id == T_SHOOT && tk.busy) shoot();
        else if (ev->timer.id == T_POLL && tk.busy && tk.asked) poll_came();
        else if (ev->timer.id == T_START) take_start(what_sel, start_delay);
        return 1;
    case UI_EV_COMMAND:
        switch (ev->command.id) {
        case C_TAKE: take_start(what_sel, delay_secs[delay_sel]); return 1;
        case C_LIST: case C_OPEN: open_shown(); return 1;
        case C_CROP: crop_begin(0); return 1;
        case C_FOLDER: vfs_mkdir_p(dir, 0755); ui_open_path(dir); return 1;
        case C_DELETE: ask_delete(); return 1;
        case C_ASK_DELETE: if (ev->command.value == 0) delete_shown(); return 1;
        case C_SAVE: crop_save(); return 1;
        case C_CANCEL: crop_cancel(); return 1;
        }
        return 0;
    case UI_EV_CHANGED:
        if (ev->command.id == C_WHAT) {
            what_sel = ev->command.value >= 0 && ev->command.value < W_COUNT ? ev->command.value : 0;
            set_hint(what_hint[what_sel]);
        } else if (ev->command.id == C_DELAY) {
            delay_sel = ev->command.value >= 0 && ev->command.value < 4 ? ev->command.value : 0;
        } else if (ev->command.id == C_LIST && !crop.on) {
            int i = ui_list_selected(list);
            if (i >= 0 && i < nshots) show_pic(shots[i].name);
        }
        return 1;
    case UI_EV_KEY:
        if (!ev->key.down) return 0;
        if (crop.on && ev->key.code == KEY_ESC) { crop_cancel(); return 1; }
        if (crop.on && ev->key.code == KEY_ENTER) { crop_save(); return 1; }
        if (!crop.on && ev->key.code == KEY_DELETE && shown[0]) { ask_delete(); return 1; }
        return 0;
    case UI_EV_RESIZE:
        redraw();
        return 0;
    case UI_EV_DESTROY:
        win = 0;
        hint_l = view = 0;
        return 0;
    }
    return 0;
}

static void make_window(void)
{
    struct ui_window_desc d = { "Screenshot", UI_POS_CENTER, 0, WIN_W, WIN_H, MIN_W, MIN_H, UI_WIN_RESIZABLE,
                                UI_ICON_IMAGE, 0, on_event, 0 };
    ui_window *w = ui_window_open(&d);
    if (!w) return;                                  /* out of memory: the old one stays */
    win = w;
    what_dd = ui_dropdown(w, M, M, 180, ROW, what_items, W_COUNT, what_sel, C_WHAT);
    delay_dd = ui_dropdown(w, M + 190, M, 150, ROW, delay_items, 4, delay_sel, C_DELAY);
    take_b = ui_button(w, WIN_W - M - 180, M, 180, ROW, "Take screenshot", C_TAKE);
    ui_widget_set_anchor(take_b, UI_ANCHOR_RIGHT | UI_ANCHOR_TOP);
    hint_l = ui_label(w, M, M + ROW + 8, WIN_W - 2 * M, 26, hint, UI_VALIGN_MIDDLE | UI_TEXT_ELLIPSIS);
    ui_widget_set_anchor(hint_l, UI_ANCHOR_LEFT | UI_ANCHOR_RIGHT | UI_ANCHOR_TOP);
    list = ui_list(w, M, TOP_H, LIST_W, WIN_H - TOP_H - M, C_LIST);
    ui_widget_set_anchor(list, UI_ANCHOR_LEFT | UI_ANCHOR_TOP | UI_ANCHOR_BOTTOM);
    int vx = M + LIST_W + M, by = WIN_H - M - ROW;
    view = ui_canvas(w, vx, TOP_H, WIN_W - vx - M, by - GAP - TOP_H, UI_CANVAS_FOCUSABLE, view_event, 0);
    ui_widget_set_anchor(view, UI_ANCHOR_LEFT | UI_ANCHOR_RIGHT | UI_ANCHOR_TOP | UI_ANCHOR_BOTTOM);
    open_b = ui_button(w, vx, by, 90, ROW, "Open", C_OPEN);
    crop_b = ui_button(w, vx + 100, by, 90, ROW, "Crop", C_CROP);
    folder_b = ui_button(w, vx + 200, by, 140, ROW, "Show in Files", C_FOLDER);
    delete_b = ui_button(w, vx + 350, by, 90, ROW, "Delete", C_DELETE);
    save_b = ui_button(w, vx, by, 120, ROW, "Save area", C_SAVE);
    cancel_b = ui_button(w, vx + 130, by, 90, ROW, "Cancel", C_CANCEL);
    ui_widget_set_anchor(open_b, UI_ANCHOR_LEFT | UI_ANCHOR_BOTTOM);
    ui_widget_set_anchor(crop_b, UI_ANCHOR_LEFT | UI_ANCHOR_BOTTOM);
    ui_widget_set_anchor(folder_b, UI_ANCHOR_LEFT | UI_ANCHOR_BOTTOM);
    ui_widget_set_anchor(delete_b, UI_ANCHOR_LEFT | UI_ANCHOR_BOTTOM);
    ui_widget_set_anchor(save_b, UI_ANCHOR_LEFT | UI_ANCHOR_BOTTOM);
    ui_widget_set_anchor(cancel_b, UI_ANCHOR_LEFT | UI_ANCHOR_BOTTOM);
    refill(shown[0] ? shown : 0, 0);
}

int main(int argc, char **argv)
{
    int take = -1;
    if (ui_init(argc, argv, "screenshot")) return 1;
    const char *home = dv_getenv("HOME");
    ksnprintf(dir, sizeof dir, "%s/Pictures/Screenshots", home && home[0] == '/' ? home : "/home/user");
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--take") && i + 1 < argc) {
            i++;
            for (int k = 0; k < W_COUNT; k++)
                if (!strcmp(argv[i], what_log[k])) take = k;
        } else if (!strcmp(argv[i], "--delay") && i + 1 < argc) {
            start_delay = (int)kstrtol(argv[++i], 0, 10);
        }
    }
    if (take >= 0) what_sel = take;
    strlcpy(hint, what_hint[what_sel], sizeof hint);
    make_window();
    if (!win) return 1;
    if (take >= 0) ui_timer_start(win, T_START, 400, 0);   /* the window is on the screen first */
    return ui_run();
}
