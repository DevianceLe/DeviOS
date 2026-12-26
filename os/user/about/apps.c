/* apps.c -- the small built-in apps: the image viewer and About.  Other
 * packages' apps register themselves (ui_app_register) and are not listed here.
 * The text viewer that was here is part of the Editor now (editor.c: files it
 * can't write open read-only; "textview" opens a file read-only in it). */
#pragma GCC optimize ("Os", "no-tree-loop-distribute-patterns")
#include "ui_priv.h"
#include "input.h"
#include "smp.h"
#include "mem.h"
#ifdef UI_BACKEND_WAYLAND
#include "dvsys.h"              /* ring 3: the state file's fd */
#include "buildnum.h"           /* Build 289.1 */
#endif

extern uint32_t boot_tsc_m;
/* Software Update is dv-software now (update.desktop, package app-software) */

/* ================================================================ image viewer */
#ifdef UI_BACKEND_WAYLAND
/* ring 3: a viewer window's state is the path it shows ("path P\n") */
static void path_save(const char *path, int fd)
{
    char b[VFS_PATH_MAX + 8];
    int n = ksnprintf(b, sizeof b, "path %s\n", path ? path : "");
    dv_write(fd, b, (size_t)n);
}
#endif

static int viewer_event(const struct ui_event *ev)
{
#ifdef UI_BACKEND_WAYLAND
    char *path = ui_window_user(ev->win);
    if (ev->type == UI_EV_SAVE_STATE) { path_save(path, ev->state.fd); return 1; }
    if (ev->type == UI_EV_DESTROY) { kmfree(path); return 0; }
#endif
    if (ev->type == UI_EV_KEY && ev->key.down && ev->key.code == KEY_ESC) { ui_window_close(ev->win); return 1; }
    if (ev->type == UI_EV_PAINT) {
        ui_fill(ev->paint.gc, ev->paint.x, ev->paint.y, ev->paint.w, ev->paint.h, ui_cur_theme.dark ? UI_HEX(0x081A19) : UI_HEX(0xDEF2F1));
        return 1;
    }
    return 0;
}

static ui_window *viewer_open(const char *path)
{
    struct image img;
    if (!path) { ui_file_dialog(0, UI_FD_OPEN, "Open a picture", "/usr/share/wallpapers", "*.bmp;*.png;*.jpg", 0); return 0; }
    int e = image_load(path, &img);
    if (e) {
        char b[200];
        ksnprintf(b, sizeof b, "%s can't be shown: %s", ui_basename(path), kstrerror(e));
        ui_message_box(0, "Image Viewer", b, UI_ICON_ERROR, 0, 0, 0);
        return 0;
    }
    int sw, sh;
    ui_screen_size(&sw, &sh);
    int maxw = sw * 70 / 100, maxh = (sh - UI_TB_H) * 70 / 100 - UI_TITLE_H;
    int w = img.w, h = img.h;
    if (w > maxw) { h = (int)((int64_t)h * maxw / w); w = maxw; }
    if (h > maxh) { w = (int)((int64_t)w * maxh / h); h = maxh; }
    if (w < 240) w = 240;
    if (h < 160) h = 160;
    char title[96];
    ksnprintf(title, sizeof title, "%s - Image Viewer", ui_basename(path));
    struct ui_window_desc d = { title, UI_POS_CENTER, 0, w, h, 200, 120, UI_WIN_RESIZABLE, UI_ICON_IMAGE, 0, viewer_event, 0 };
#ifdef UI_BACKEND_WAYLAND
    d.user = kstrdup(path);
#endif
    ui_window *win = ui_window_open(&d);
    if (win) {
        ui_widget *iv = ui_image_view(win, 0, 0, w, h, &img);
        ui_widget_set_anchor(iv, UI_ANCHOR_LEFT | UI_ANCHOR_RIGHT | UI_ANCHOR_TOP | UI_ANCHOR_BOTTOM);
        ui_mk("viewer: open \"%s\" %dx%d", path, img.w, img.h);
#ifdef UI_BACKEND_WAYLAND
        ui_state_changed(win);  /* saved once, so a crash brings it back too */
#endif
    }
#ifdef UI_BACKEND_WAYLAND
    else kmfree(d.user);
#endif
    image_free(&img);
    return win;
}
static void viewer_launch(const char *path) { viewer_open(path); }

/* ================================================================ About */
static int about_event(const struct ui_event *ev)
{
    if (ev->type == UI_EV_PAINT) {
        ui_gc *g = ev->paint.gc;
        int cw, ch;
        ui_window_size(ev->win, &cw, &ch);
        ui_gradient(g, 0, 0, cw, 150, gfx_alpha(ui_cur_theme.accent, 90), gfx_alpha(ui_cur_theme.accent, 0));
        ui_icon(g, ICON_X_LOGO, 48, 32, 36);
        ui_text(g, ui_font(UI_FONT_HEADING), 100, 34, "DeviOS", -1, ui_color_of(UI_C_TEXT));
        ui_text(g, ui_font(UI_FONT_BODY), 100, 68, "A small purple operating system.", -1, ui_color_of(UI_C_TEXT_DIM));
        char l[5][96];
        uint64_t up = clock_ms() / 1000;
        int sw, sh;
        ui_screen_size(&sw, &sh);
        char nb[24];
        if (debug_build_number() > 0)                         /* "Build 289.1 (id)" for a point release */
            ksnprintf(l[0], sizeof l[0], "Build\t%s (%s)", build_num(nb, sizeof nb, debug_build_number(), debug_build_point()), debug_build_id());
        else ksnprintf(l[0], sizeof l[0], "Build\t%s", debug_build_id());
        ksnprintf(l[1], sizeof l[1], "Processors\t%d", smp_cpus());
        ksnprintf(l[2], sizeof l[2], "Memory\t%u MB", mem_total_mb());
        ksnprintf(l[3], sizeof l[3], "Screen\t%d x %d", sw, sh);
        ksnprintf(l[4], sizeof l[4], "Up for\t%u h %02u min %02u s", (unsigned)(up / 3600), (unsigned)(up / 60 % 60), (unsigned)(up % 60));
        for (int i = 0; i < 5; i++) {
            char *tab = strchr(l[i], '\t');
            *tab = 0;
            ui_text(g, ui_font(UI_FONT_BOLD), 40, 130 + i * 28, l[i], -1, ui_color_of(UI_C_TEXT_DIM));
            ui_text(g, ui_font(UI_FONT_BODY), 170, 130 + i * 28, tab + 1, -1, ui_color_of(UI_C_TEXT));
        }
        return 0;
    }
    if (ev->type == UI_EV_COMMAND && ev->widget) { ui_window_close(ev->win); return 1; }
    return 0;
}

static void about_launch(const char *arg)
{
    (void)arg;
    struct ui_window_desc d = { "About DeviOS", UI_POS_CENTER, 0, 460, 330, 0, 0, 0, UI_ICON_INFO, 0, about_event, 0 };
    ui_window *w = ui_window_open(&d);
    if (!w) return;
    ui_widget *b = ui_button(w, 460 - 24 - 96, 330 - 20 - 32, 96, 32, "Close", 1);
    ui_button_set_style(b, UI_BUTTON_DEFAULT);
    ui_widget_focus(b);
}

#ifndef UI_BACKEND_WAYLAND   /* in ring 3 each app is its own program (main below) */
void apps_register(void)
{
    static const struct ui_app viewer = { "viewer", "Image Viewer", "Accessories", UI_ICON_IMAGE, ".bmp .png .jpg .jpeg .gif .ppm", 0, viewer_launch };
    static const struct ui_app about = { "about", "About DeviOS", "System", UI_ICON_INFO, 0, 0, about_launch };
    ui_app_register_builtin(&viewer, 1, 0);
    /* the Camera is dv-camera (ring 3) and the webcam driver the module uvcvideo */
    ui_app_register_builtin(&about, 0, 0);
}
#endif

#ifdef UI_BACKEND_WAYLAND
/* dv-viewer, dv-about: one program, two apps, picked by the name it was started as
 * (or DV_APP_ID).  The viewer comes back after a restart with the file it showed. */
int main(int argc, char **argv)
{
    const char *me = dv_getenv("DV_APP_ID");
    if (!me || !*me) {
        me = argc > 0 ? ui_basename(argv[0]) : "";
        if (!strncmp(me, "dv-", 3)) me += 3;
    }
    ui_window *(*open)(const char *) = !strcmp(me, "viewer") ? viewer_open : 0;
    if (!open && strcmp(me, "about")) {
        klog(KLOG_ERR, "apps: start this program as dv-viewer or dv-about (not \"%s\")", me);
        return 2;
    }
    if (ui_init(argc, argv, me)) return 1;
    if (!open) { about_launch(0); return ui_run(); }
    int restored = 0;
    while (ui_restore_pending() > 0) {
        char b[VFS_PATH_MAX + 8];
        long n = ui_restore_peek(b, sizeof b - 1);
        ui_window *w = 0;
        if (n > 5 && !strncmp(b, "path ", 5)) {
            b[n] = 0;
            char *e = strchr(b, '\n');
            if (e) *e = 0;
            w = open(b + 5);
        }
        if (w) restored++;
        else ui_restore_skip();
    }
    if (!restored || argc > 1) open(argc > 1 ? argv[1] : 0);
    return ui_run();
}
#endif
