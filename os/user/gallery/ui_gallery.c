/* ui_gallery.c -- the widget gallery ("gallery", Development): every
 * widget, a menu bar, a context menu and the dialogs, in the current theme.
 * It is the toolkit's test bench: it logs "ui: command ..." for buttons and
 * "gallery: ..." for values, which the tests read.
 *
 * the same file is also the ring-3 program dv-gallery (built with
 * -DUI_BACKEND_WAYLAND against libdvui: main() at the end), the pilot of
 * apps as programs.  Both builds have the frame-rate bench:
 *   gallery.bench=N on the kernel command line, or `dv-gallery --bench N`:
 *   N frames scrolling the canvas, then N frames repainting the whole
 *   window, each driven by a 1 ms timer; logs
 *   "gallery: bench <phase> frames=F ms=T fps=X.Y compose_us=C (<build>)".
 * In ring 3 the gallery also keeps its state across restarts:
 * slider, text, tab and list selection. */
#include "ui_priv.h"
#include "input.h"
#ifdef UI_BACKEND_WAYLAND
#include "dvsys.h"
#define GAL_BUILD "ring 3"
#else
#define GAL_BUILD "in-kernel"
#endif

enum { G_PRIMARY = 1, G_SECOND, G_DISABLED, G_ICON_INFO, G_ICON_WARN, G_ICON_SET, G_ICON_RELOAD,
       G_TEXT, G_PASS, G_CHECK1, G_CHECK2, G_SLIDER, G_ACCENT, G_THEME, G_LIST, G_TABS,
       G_MSG, G_FILE, G_INPUT, G_NOTIFY, G_SAVE,
       G_R_MSG, G_R_FILE, G_R_INPUT, G_R_SAVE,
       G_M_CLOSE, G_M_DUSK, G_M_LILAC, G_M_ANIM, G_M_ABOUT, G_M_CUT, G_M_COPY, G_M_PASTE, G_M_SUB1, G_M_SUB2 };

struct gallery {
    ui_window *win;
    ui_widget *field, *slider_val, *tab_label, *theme_dd, *accent_dd, *list, *canvas, *progress, *slider, *tabs;
};
static ui_window *gal_win;

/* ------------------------------------------------------------------ the bench */
#define G_BENCH_TIMER 0x6A11
static int bench_n, bench_exit;
static struct { int phase, frames; uint64_t t0; int64_t compose; } bench;

static void bench_count(int phase)
{
    if (bench.phase != phase) return;
    bench.frames++;
    bench.compose += wm_compose_us_last;
}

static void bench_tick(struct gallery *g)
{
    if (!bench.phase) { bench.phase = 1; bench.frames = 0; bench.compose = 0; bench.t0 = clock_us(); }
    if (bench.frames >= bench_n) {
        uint64_t us = clock_us() - bench.t0;
        if (!us) us = 1;
        int fps10 = (int)((uint64_t)bench.frames * 10000000ull / us);
        ui_mk("gallery: bench %s frames=%d ms=%d fps=%d.%d compose_us=%d (" GAL_BUILD ")",
              bench.phase == 1 ? "canvas" : "window", bench.frames, (int)(us / 1000), fps10 / 10, fps10 % 10,
              bench.frames ? (int)(bench.compose / bench.frames) : 0);
        if (bench.phase == 1) { bench.phase = 2; bench.frames = 0; bench.compose = 0; bench.t0 = clock_us(); }
        else {
            bench.phase = 0;
            ui_timer_stop(g->win, G_BENCH_TIMER);
            ui_mk("gallery: bench done");
            if (bench_exit) ui_window_close(g->win);
            return;
        }
    }
    if (bench.phase == 1) {
        int sx, sy, vw, vh;
        ui_canvas_scroll(g->canvas, &sx, &sy);
        ui_canvas_size(g->canvas, &vw, &vh);
        int max = 12 * 56 + 12 - vh;
        sy = max > 0 ? (sy + 3) % max : 0;
        ui_canvas_scroll_to(g->canvas, sx, sy);
    } else ui_window_invalidate(g->win, 0, 0, -1, -1);
}

/* ------------------------------------------------------------------ state (ring 3) */
#ifdef UI_BACKEND_WAYLAND
static void state_save(struct gallery *g, int fd)
{
    char b[400], t[256];
    ui_widget_text(g->field, t, sizeof t);
    for (char *p = t; *p; p++) if (*p == '\n') *p = ' ';
    int n = ksnprintf(b, sizeof b, "slider=%d\ntab=%d\nlist=%d\ntext=%s\n", ui_widget_value(g->slider),
                      ui_widget_value(g->tabs), ui_list_selected(g->list), t);
    if (n > (int)sizeof b - 1) n = (int)sizeof b - 1;
    dv_write(fd, b, (size_t)n);
}

static void state_restore(struct gallery *g, int fd)
{
    char b[512];
    long n = dv_read(fd, b, sizeof b - 1);
    if (n <= 0) return;
    b[n] = 0;
    for (char *s = b; *s; ) {
        char *e = s;
        while (*e && *e != '\n') e++;
        char c = *e;
        *e = 0;
        if (!strncmp(s, "slider=", 7)) {
            int v = (int)kstrtol(s + 7, 0, 10);
            char t[16];
            ui_widget_set_value(g->slider, v);
            ksnprintf(t, sizeof t, "%d %%", v);
            ui_widget_set_text(g->slider_val, t);
            ui_progress_set(g->progress, v * 10);
        } else if (!strncmp(s, "tab=", 4)) ui_widget_set_value(g->tabs, (int)kstrtol(s + 4, 0, 10));
        else if (!strncmp(s, "list=", 5)) ui_list_select(g->list, (int)kstrtol(s + 5, 0, 10));
        else if (!strncmp(s, "text=", 5)) ui_widget_set_text(g->field, s + 5);
        s = c ? e + 1 : e;
    }
    ui_mk("gallery: restored slider=%d tab=%d list=%d", ui_widget_value(g->slider), ui_widget_value(g->tabs),
          ui_list_selected(g->list));
}
#endif

static const char *const accent_names[] = { "Orchid", "Magenta", "Violet", "Teal", "Amber" };
static const uint32_t accent_vals[] = { 0xA855D8, 0xE0459B, 0x7C5CFF, 0x2BB3A3, 0xE8A23A };
static const char *const theme_names[] = { "Dusk (dark)", "Lilac (light)" };
static const char *const tab_names[] = { "Controls", "Lists", "Canvas" };

static const struct ui_menu_item file_items[] = {
    { "Open...", G_FILE, MOD_LCTRL, KEY_O, 0, 0, 0 },
    { "Save as...", G_SAVE, MOD_LCTRL | MOD_LSHIFT, KEY_S, 0, 0, 0 },
    { 0, 0, 0, 0, 0, 0, 0 },
    { "Close", G_M_CLOSE, MOD_LCTRL, KEY_W, 0, 0, 0 },
};
static const struct ui_menu_item view_items[] = {
    { "Dusk theme", G_M_DUSK, 0, 0, 0, 0, 0 },
    { "Lilac theme", G_M_LILAC, 0, 0, 0, 0, 0 },
    { 0, 0, 0, 0, 0, 0, 0 },
    { "Animations", G_M_ANIM, 0, 0, 0, 0, 0 },
};
static const struct ui_menu_item help_items[] = {
    { "About the gallery", G_M_ABOUT, 0, KEY_F1 + 0, 0, 0, 0 },
};
static const struct ui_menu gal_menus[] = {
    { "File", file_items, 4 },
    { "View", view_items, 4 },
    { "Help", help_items, 1 },
};
static const struct ui_menu_item more_items[] = {
    { "Sparkle", G_M_SUB1, 0, 0, 0, 0, 0 },
    { "Shimmer", G_M_SUB2, 0, 0, 0, 0, 0 },
};
static const struct ui_menu_item ctx_items[] = {
    { "Cut", G_M_CUT, MOD_LCTRL, KEY_X, 0, 0, 0 },
    { "Copy", G_M_COPY, MOD_LCTRL, KEY_C, 0, 0, 0 },
    { "Paste", G_M_PASTE, MOD_LCTRL, KEY_V, UI_MI_DISABLED, 0, 0 },
    { 0, 0, 0, 0, 0, 0, 0 },
    { "More", 0, 0, 0, 0, more_items, 2 },
};

static void sync_menus(struct gallery *g)
{
    ui_menu_set_flags(g->win, G_M_DUSK, ui_cur_theme.dark ? UI_MI_CHECKED : 0);
    ui_menu_set_flags(g->win, G_M_LILAC, ui_cur_theme.dark ? 0 : UI_MI_CHECKED);
    ui_menu_set_flags(g->win, G_M_ANIM, ui_cur_theme.animations ? UI_MI_CHECKED : 0);
    ui_widget_set_value(g->theme_dd, ui_cur_theme.dark ? 0 : 1);
    for (int i = 0; i < 5; i++) if ((ui_cur_theme.accent & 0xFFFFFF) == accent_vals[i]) ui_widget_set_value(g->accent_dd, i);
}

static void set_theme(int dark, int accent_idx, int anim)
{
    struct ui_theme t;
    ui_theme_get(&t);
    if (dark >= 0) t.dark = dark;
    if (accent_idx >= 0) t.accent = UI_HEX(accent_vals[accent_idx]);
    if (anim >= 0) t.animations = anim;
    ui_theme_set(&t);
}

static int canvas_event(const struct ui_event *ev)
{
    if (ev->type == UI_EV_PAINT) {
        ui_gc *g = ev->paint.gc;
        static const uint32_t cols[] = { 0xA855D8, 0xE0459B, 0x7C5CFF, 0x2BB3A3, 0xE8A23A, 0x4A3A6A };
        bench_count(1);
        ui_fill(g, ev->paint.x, ev->paint.y, ev->paint.w, ev->paint.h, ui_color_of(UI_C_SURFACE));
        for (int y = 0; y < 12; y++)
            for (int x = 0; x < 16; x++) {
                int px = 12 + x * 72, py = 12 + y * 56;
                if (px > ev->paint.x + ev->paint.w || py > ev->paint.y + ev->paint.h || px + 64 < ev->paint.x || py + 48 < ev->paint.y) continue;
                ui_fill_round(g, px, py, 64, 48, 8, UI_HEX(cols[(x + y) % 6]));
                char b[8];
                ksnprintf(b, sizeof b, "%c%d", 'A' + y, x + 1);
                ui_text(g, ui_font(UI_FONT_SMALL), px + 8, py + 6, b, -1, UI_HEX(0xFFFFFF));
            }
        return 1;
    }
    if (ev->type == UI_EV_MOUSE_DOWN) {
        ui_mk("gallery: canvas click %d,%d", ev->mouse.x, ev->mouse.y);
        return 1;
    }
    return 0;
}

static int gal_event(const struct ui_event *ev)
{
    struct gallery *g = ui_window_user(ev->win);
    if (!g) return 0;
    char buf[256];
    switch (ev->type) {
    case UI_EV_COMMAND:
        if (ev->widget && (ev->widget->type == WT_BUTTON || ev->widget->type == WT_ICONBTN))
            ui_mk("ui: command gallery %d \"%s\"", ev->command.id, ev->command.text ? ev->command.text : "");
        switch (ev->command.id) {
        case G_MSG: {
            static const char *const b[] = { "OK", "Cancel" };
            ui_message_box(g->win, "A message box", "Message boxes explain what happened and ask what to do next. "
                           "This one has two buttons.", UI_ICON_INFO, b, 2, G_R_MSG);
            return 1;
        }
        case G_FILE: ui_file_dialog(g->win, UI_FD_OPEN, "Open a file", "/usr/share/wallpapers", 0, G_R_FILE); return 1;
        case G_SAVE: ui_file_dialog(g->win, UI_FD_SAVE, "Save as", "/tmp/untitled.txt", "*.txt", G_R_SAVE); return 1;
        case G_INPUT: ui_input_dialog(g->win, "Your name", "What should DeviOS call you?", "Deviant", G_R_INPUT); return 1;
        case G_NOTIFY: ui_notify("Hello from the gallery", "Notifications slide in above the tray and leave after five seconds.", UI_ICON_INFO); return 1;
        case G_R_MSG: case G_R_FILE: case G_R_INPUT: case G_R_SAVE:
            ui_mk("gallery: result %d value=%d \"%s\"", ev->command.id, ev->command.value, ev->command.text ? ev->command.text : "");
            if (ev->command.id == G_R_FILE && ev->command.value == 0 && ev->command.text) ui_open_path(ev->command.text);
            return 1;
        case G_TEXT:
            ui_widget_text(g->field, buf, sizeof buf);
            ui_mk("gallery: enter \"%s\"", buf);
            return 1;
        case G_LIST:
            ui_mk("gallery: activate \"%s\"", ev->command.text ? ev->command.text : "");
            return 1;
        case G_M_CLOSE: ui_window_close(g->win); return 1;
        case G_M_DUSK: set_theme(1, -1, -1); return 1;
        case G_M_LILAC: set_theme(0, -1, -1); return 1;
        case G_M_ANIM: set_theme(-1, -1, !ui_cur_theme.animations); return 1;
        case G_M_ABOUT: ui_app_launch("about", 0); return 1;
        default:
            if (!ev->widget) ui_mk("gallery: menu %d \"%s\"", ev->command.id, ev->command.text ? ev->command.text : "");
            return 1;
        }
    case UI_EV_PAINT:
        bench_count(2);
        return 0;
    case UI_EV_TIMER:
        if (ev->timer.id == G_BENCH_TIMER) { bench_tick(g); return 1; }
        return 0;
#ifdef UI_BACKEND_WAYLAND
    case UI_EV_SAVE_STATE: state_save(g, ev->state.fd); return 1;
    case UI_EV_RESTORE_STATE: state_restore(g, ev->state.fd); return 1;
    case UI_EV_OPEN: ui_window_focus(g->win); return 1;
#endif
    case UI_EV_CHANGED:
#ifdef UI_BACKEND_WAYLAND
        ui_state_changed(g->win);
#endif
        switch (ev->command.id) {
        case G_TEXT: ui_widget_text(g->field, buf, sizeof buf); ui_mk("gallery: text \"%s\"", buf); break;
        case G_SLIDER:
            ksnprintf(buf, sizeof buf, "%d %%", ev->command.value);
            ui_widget_set_text(g->slider_val, buf);
            ui_progress_set(g->progress, ev->command.value * 10);
            ui_mk("gallery: slider %d", ev->command.value);
            break;
        case G_CHECK1: case G_CHECK2: ui_mk("gallery: check %d = %d", ev->command.id, ev->command.value); break;
        case G_ACCENT: ui_mk("gallery: accent \"%s\"", accent_names[ev->command.value]); set_theme(-1, ev->command.value, -1); break;
        case G_THEME: ui_mk("gallery: theme \"%s\"", theme_names[ev->command.value]); set_theme(ev->command.value == 0, -1, -1); break;
        case G_LIST: ui_mk("gallery: select \"%s\"", ev->command.text ? ev->command.text : ""); break;
        case G_TABS:
            ksnprintf(buf, sizeof buf, "The \"%s\" tab is selected.", tab_names[ev->command.value]);
            ui_widget_set_text(g->tab_label, buf);
            break;
        }
        return 1;
    case UI_EV_THEME:
        sync_menus(g);
        return 0;
    case UI_EV_MOUSE_DOWN:
        if (ev->mouse.button == INPUT_BTN_RIGHT) { ui_popup_menu(g->win, ev->mouse.x, ev->mouse.y, ctx_items, 5); return 1; }
        return 0;
    case UI_EV_DESTROY:
        kmfree(g);
        gal_win = 0;
        return 1;
    }
    return 0;
}

static void gallery_launch(const char *arg)
{
    (void)arg;
    if (ui_window_alive(gal_win)) { ui_window_focus(gal_win); return; }
    struct gallery *g = kzalloc(sizeof *g);
    if (!g) return;
    struct ui_window_desc d = { "Widget Gallery", UI_POS_CENTER, 0, 920, 668, 600, 400, UI_WIN_RESIZABLE, ICON_X_GALLERY, 0, gal_event, g };
    ui_window *w = ui_window_open(&d);
    if (!w) { kmfree(g); return; }
    g->win = w;
    gal_win = w;
    ui_window_set_menubar(w, gal_menus, 3);
    ui_label(w, 24, 14, 400, 32, "Widget gallery", UI_VALIGN_MIDDLE | 0x10000);
    g->theme_dd = ui_dropdown(w, 920 - 24 - 180, 14, 180, 32, theme_names, 2, ui_cur_theme.dark ? 0 : 1, G_THEME);
    ui_widget_set_anchor(g->theme_dd, UI_ANCHOR_RIGHT | UI_ANCHOR_TOP);
    g->accent_dd = ui_dropdown(w, 920 - 24 - 180 - 12 - 150, 14, 150, 32, accent_names, 5, 0, G_ACCENT);
    ui_widget_set_anchor(g->accent_dd, UI_ANCHOR_RIGHT | UI_ANCHOR_TOP);
    g->tabs = ui_tabs(w, 24, 56, 872, 36, tab_names, 3, G_TABS);
    g->tab_label = ui_label(w, 24, 96, 500, 24, "The \"Controls\" tab is selected.", UI_VALIGN_MIDDLE | 0x40000);

    ui_group(w, 24, 128, 428, 150, "Buttons");
    ui_widget *p = ui_button(w, 40, 168, 120, 32, "Primary", G_PRIMARY);
    ui_button_set_style(p, UI_BUTTON_DEFAULT);
    ui_button(w, 168, 168, 120, 32, "Secondary", G_SECOND);
    ui_widget *dis = ui_button(w, 296, 168, 120, 32, "Disabled", G_DISABLED);
    ui_widget_enable(dis, 0);
    ui_icon_button(w, 40, 216, 40, 40, UI_ICON_INFO, "Information", G_ICON_INFO);
    ui_icon_button(w, 88, 216, 40, 40, UI_ICON_WARNING, "Warning", G_ICON_WARN);
    ui_icon_button(w, 136, 216, 40, 40, UI_ICON_SETTINGS, "Settings", G_ICON_SET);
    ui_icon_button(w, 184, 216, 40, 40, UI_ICON_RELOAD, "Reload", G_ICON_RELOAD);

    ui_group(w, 468, 128, 428, 150, "Text");
    g->field = ui_textfield(w, 484, 168, 396, 32, "Type here", G_TEXT);
    ui_widget *pw = ui_textfield(w, 484, 208, 194, 32, "", G_PASS);       /* empty first: ui.h, UI_TF_PASSWORD */
    ui_textfield_set_flags(pw, UI_TF_PASSWORD);
    ui_widget_set_text(pw, "secret");
    ui_widget *ro = ui_textfield(w, 686, 208, 194, 32, "Read only", 0);
    ui_textfield_set_flags(ro, UI_TF_READONLY);
    ui_label(w, 484, 244, 396, 24, "Ctrl+C, Ctrl+X, Ctrl+V and Ctrl+A work in fields.", UI_VALIGN_MIDDLE | 0x20000 | 0x40000);

    ui_group(w, 24, 294, 428, 186, "Choices");
    ui_checkbox(w, 40, 332, 200, 28, "Enable sparkles", 1, G_CHECK1);
    ui_checkbox(w, 240, 332, 200, 28, "Show hidden files", 0, G_CHECK2);
    g->slider = ui_slider(w, 40, 372, 300, 32, 0, 100, 40, G_SLIDER);
    g->slider_val = ui_label(w, 350, 372, 80, 32, "40 %", UI_VALIGN_MIDDLE);
    static const char *const sizes[] = { "Small", "Medium", "Large", "Enormous" };
    ui_dropdown(w, 40, 424, 200, 32, sizes, 4, 1, 0);

    ui_group(w, 468, 294, 428, 186, "List");
    g->list = ui_list(w, 484, 330, 396, 136, G_LIST);
    static const char *const rows[] = { "Aurora", "Nebula", "Quasar", "Pulsar", "Comet", "Eclipse", "Zenith", "Nova" };
    static const int ricons[] = { UI_ICON_FOLDER, UI_ICON_IMAGE, UI_ICON_TEXT, UI_ICON_AUDIO, UI_ICON_PROGRAM, UI_ICON_DISK, UI_ICON_FILE, UI_ICON_USB };
    for (int i = 0; i < 8; i++) ui_list_add(g->list, rows[i], ricons[i]);
    ui_list_select(g->list, 1);

    ui_group(w, 24, 496, 872, 108, "Progress and canvas");
    g->progress = ui_progress(w, 40, 532, 300, 12);
    ui_progress_set(g->progress, 400);
    ui_widget *ind = ui_progress(w, 40, 564, 300, 12);
    ui_progress_set(ind, -1);
    g->canvas = ui_canvas(w, 360, 528, 520, 64, UI_CANVAS_VSCROLL | UI_CANVAS_HSCROLL, canvas_event, g);
    ui_canvas_set_extent(g->canvas, 16 * 72 + 12, 12 * 56 + 12);

    ui_button(w, 24, 620, 140, 32, "Message box", G_MSG);
    ui_button(w, 172, 620, 140, 32, "File dialog", G_FILE);
    ui_button(w, 320, 620, 140, 32, "Input dialog", G_INPUT);
    ui_button(w, 468, 620, 140, 32, "Notify", G_NOTIFY);
    sync_menus(g);
    if (!bench_n) bench_n = (int)kcmdline_int("gallery.bench", 0);
    if (bench_n > 0) {
        ui_mk("gallery: bench start %d frames (" GAL_BUILD ")", bench_n);
        ui_timer_start(w, G_BENCH_TIMER, 1, 1);
    }
}

void gallery_register(void)
{
    static const struct ui_app a = { "gallery", "Widget Gallery", "Development", ICON_X_GALLERY, 0, 0, gallery_launch };
    ui_app_register_builtin(&a, 0, 0);
}

#ifdef UI_BACKEND_WAYLAND
/* dv-gallery: the gallery as a ring-3 program (the pilot) */
int main(int argc, char **argv)
{
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--bench") && i + 1 < argc) bench_n = (int)kstrtol(argv[++i], 0, 10);
        else if (!strcmp(argv[i], "--bench-exit")) bench_exit = 1;
    }
    if (ui_init(argc, argv, "gallery")) return 1;
    gallery_launch(0);
    if (!gal_win) return 1;
    return ui_run();
}
#endif
