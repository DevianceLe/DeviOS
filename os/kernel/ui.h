/* ui.h -- contract: THE widget toolkit every app uses, the app
 * registry, the theme, and the boot intro's hooks.
 *
 * Provider: kernel/ui.c and friends, wm.c, desktop.c, intro.c.
 * Users:    Terminal, Editor, Settings, Browser,
 *           the auto-install progress screen, optional
 *           volume popup, and the
 *           kernel's boot sequence (intro_*).
 *
 * MODEL
 *  - Windows are retained: each has a backing surface the app paints into
 *    when the toolkit asks (UI_EV_PAINT).  The window manager composes the
 *    surfaces (rounded corners, shadows, translucency, open/close/minimise
 *    animations) on all CPUs.  An app never draws on the screen directly.
 *  - Everything here runs on CPU 0: from the main loop (event handlers) or
 *    from a cooperative task (task.h).  Never from another CPU or interrupt
 *    context.  Event handlers must not block (task.h rule 4): spawn a task
 *    for network, disk or long work, and let it update the window
 *    (ui_window_invalidate, ui_widget_set_text ...) as it goes.  Functions
 *    ending in _wait block and are for tasks only (-EAGAIN on task 0).
 *  - Coordinates are pixels.  Window positions are screen coordinates of the
 *    frame; widget rectangles and mouse events are CONTENT coordinates
 *    (0,0 = top-left of the window's content area, under the title bar and
 *    the menu bar).
 *  - Text is UTF-8 everywhere.  The fonts cover at least ASCII, Latin-1,
 *    general punctuation (U+2010-U+2027, U+20AC) and arrows; the mono font
 *    also box drawing (U+2500-U+257F) and block elements (U+2580-U+259F).
 *    Missing characters draw as a box.
 *  - Colours are 0xAARRGGBB with straight alpha; 0xFF.. is opaque.  NOTE:
 *    vga.c's 0x00RRGGBB values are opaque colours with alpha 0 by this rule,
 *    so always build colours with UI_RGB/UI_ARGB here.
 *
 * MARKERS (tests find things through the log, never through pixel guesses):
 *   wm: open "<title>" x,y,w,h            frame, screen coordinates
 *   ui: content "<title>" x,y,w,h         content area, screen coordinates
 *   ui: widget "<title>" "<label>" x,y,w,h   every labelled widget (button,
 *        field, checkbox, tab, list ...) in SCREEN coordinates, logged when
 *        it is created and again whenever it moves (window move or resize)
 *   wm: focus "<title>"   wm: close "<title>"   wm: desktop up
 *   ui: menu "<title>" "<item>" x,y,w,h   items of an open menu
 *   ui: dialog "<title>" "<text>"         a message box opened
 *   ui: notify "<title>"                  a notification shown
 *
 * STUB for consumers before integration: implement the subset you use on
 * top of the base tree's wm.c (it has windows, menus, scrollbars, bevel
 * drawing and vc_text), with weak symbols, in kernel/stub_<id>.c.  Keep the
 * markers, so your tests do not change at integration. */
#ifndef UI_H
#define UI_H
#include <stdint.h>
#include <stddef.h>
#include "input.h"
#include "image.h"

typedef uint32_t ui_color;
#define UI_ARGB(a, r, g, b) ((ui_color)(((uint32_t)(a) << 24) | ((uint32_t)(r) << 16) | ((uint32_t)(g) << 8) | (uint32_t)(b)))
#define UI_RGB(r, g, b)     UI_ARGB(0xFF, r, g, b)
#define UI_HEX(rgb)         ((ui_color)(0xFF000000u | (uint32_t)(rgb)))   /* UI_HEX(0xA855D8) */

struct ui_rect { int x, y, w, h; };

typedef struct ui_window ui_window;
typedef struct ui_widget ui_widget;
typedef struct ui_gc     ui_gc;
struct font;                                  /* kernel/font.h */

/* ------------------------------------------------------------------ fonts */
#define UI_FONT_BODY      0    /* the interface font */
#define UI_FONT_BOLD      1    /* window titles, headings in dialogs */
#define UI_FONT_SMALL     2    /* status bars, captions, the clock */
#define UI_FONT_MONO      3    /* terminal, editor, code: fixed advance for every glyph */
#define UI_FONT_MONO_BOLD 4
#define UI_FONT_HEADING   5    /* large headings (Settings page titles) */
#define UI_FONT_TITLE     6    /* the very large "DeviOS" title */
const struct font *ui_font(int role);
#define UI_FAMILY_SANS 0
#define UI_FAMILY_MONO 1
#define UI_FAMILY_SERIF 2      /* may map to sans if no serif face ships */
/* The installed face nearest to px pixels (line height); never 0.  The
 * browser uses this for h1-h6, small, big, code, b, i. */
const struct font *ui_font_find(int family, int px, int bold, int italic);
int ui_font_height(const struct font *f);     /* line box height */
int ui_font_ascent(const struct font *f);     /* baseline below the line top */
/* Width in pixels of n bytes of UTF-8 (n < 0: up to the NUL). */
int ui_text_width(const struct font *f, const char *s, int n);
/* How many bytes of s fit in max_w pixels (for wrapping and hit tests). */
int ui_text_fit(const struct font *f, const char *s, int n, int max_w);

/* ---------------------------------------------------------------- drawing
 * A ui_gc is handed to paint handlers.  Its origin is the top-left of what
 * is being painted (window content, or a canvas widget minus its scroll
 * offset); it clips to the damaged area.  All calls blend when alpha < 0xFF. */
void ui_fill(ui_gc *g, int x, int y, int w, int h, ui_color c);
void ui_fill_round(ui_gc *g, int x, int y, int w, int h, int radius, ui_color c);   /* anti-aliased corners */
void ui_frame(ui_gc *g, int x, int y, int w, int h, int thickness, ui_color c);
void ui_frame_round(ui_gc *g, int x, int y, int w, int h, int radius, int thickness, ui_color c);
void ui_gradient(ui_gc *g, int x, int y, int w, int h, ui_color top, ui_color bottom);  /* vertical */
void ui_line(ui_gc *g, int x0, int y0, int x1, int y1, ui_color c);                     /* 1 px, anti-aliased */
/* Text with its line box's top-left at (x, y); n < 0 = up to NUL.  Returns
 * the x just past the text. */
int  ui_text(ui_gc *g, const struct font *f, int x, int y, const char *s, int n, ui_color c);
#define UI_ALIGN_LEFT    0x00
#define UI_ALIGN_CENTER  0x01
#define UI_ALIGN_RIGHT   0x02
#define UI_VALIGN_TOP    0x00
#define UI_VALIGN_MIDDLE 0x10
#define UI_VALIGN_BOTTOM 0x20
#define UI_TEXT_ELLIPSIS 0x100   /* cut with "..." when too wide */
#define UI_TEXT_WRAP     0x200   /* word-wrap inside the box */
/* Text laid out in a box; returns the height used. */
int  ui_text_box(ui_gc *g, const struct font *f, struct ui_rect box, const char *s, ui_color c, uint32_t flags);
void ui_image(ui_gc *g, int x, int y, const struct image *img);                       /* alpha-blended */
void ui_image_scaled(ui_gc *g, int x, int y, int w, int h, const struct image *img);  /* bilinear */
#define UI_ICON_NONE      0
#define UI_ICON_TERMINAL  1
#define UI_ICON_EDITOR    2
#define UI_ICON_SETTINGS  3
#define UI_ICON_BROWSER   4
#define UI_ICON_INSTALLER 5
#define UI_ICON_FILES     6
#define UI_ICON_FOLDER    7
#define UI_ICON_FILE      8
#define UI_ICON_TEXT      9
#define UI_ICON_IMAGE    10
#define UI_ICON_AUDIO    11
#define UI_ICON_PROGRAM  12
#define UI_ICON_NETWORK  13
#define UI_ICON_VOLUME   14
#define UI_ICON_DISK     15
#define UI_ICON_USB      16
#define UI_ICON_INFO     17
#define UI_ICON_WARNING  18
#define UI_ICON_ERROR    19
#define UI_ICON_QUESTION 20
#define UI_ICON_LOCK     21    /* the browser's padlock */
#define UI_ICON_BACK     22
#define UI_ICON_FORWARD  23
#define UI_ICON_RELOAD   24
#define UI_ICON_HOME     25
#define UI_ICON_COUNT    26
void ui_icon(ui_gc *g, int icon, int size /* 16, 24, 32 or 48 */, int x, int y);
/* an app's own icon (freedesktop theme PNGs) as an icon number
 * >= UI_ICON_DYN that ui_icon() draws like the built-in ones; imgs are the
 * sizes found (each slot takes the nearest, scaled; the caller keeps them).
 * 0 when full (64) or out of memory. */
#define UI_ICON_DYN      0x1000
int  ui_icon_add(const struct image *const *imgs, int nimg);
/* The icon of an app id (a Wayland app_id, a package's app, a .desktop id):
 * its manifest's Icon= (or the id itself) looked up in /usr/share/icons/devios,
 * hicolor and /usr/share/pixmaps; cached.  0 when it has none of its own. */
int  ui_app_icon_id(const char *app_id);
const char *ui_app_icon_name(int i);    /* entry i's theme icon name ("" = a UI_ICON_* one) */
int  ui_app_theme_icon(const char *name);   /* ring 3: that theme icon, loaded (an icon id, 0 = none) */
/* Narrow the clip (and move the origin by x, y); pop restores. */
void ui_push(ui_gc *g, int x, int y, int w, int h);
void ui_pop(ui_gc *g);
/* Direct pixel access for fast custom painters (terminal cells, the
 * browser's page): 0x00RRGGBB opaque pixels, `stride` per row.  *x0,*y0 is
 * where the gc's origin lies in that buffer; the clip is *clip (buffer
 * coordinates).  Write only inside the clip. */
uint32_t *ui_gc_pixels(ui_gc *g, int *stride, int *x0, int *y0, struct ui_rect *clip);

/* ----------------------------------------------------------------- events */
#define UI_EV_PAINT        1   /* paint: window background (then widgets draw on top) or a canvas */
#define UI_EV_KEY          2   /* key: press/release, for the focused widget then the window */
#define UI_EV_MOUSE_DOWN   3
#define UI_EV_MOUSE_UP     4
#define UI_EV_MOUSE_MOVE   5   /* also while dragging outside (the toolkit captures the pointer) */
#define UI_EV_WHEEL        6
#define UI_EV_MOUSE_LEAVE  7
#define UI_EV_RESIZE       8   /* content size changed (widgets with anchors already moved) */
#define UI_EV_FOCUS        9
#define UI_EV_BLUR        10
#define UI_EV_CLOSE       11   /* the user asked to close: return 1 to veto (e.g. "Save changes?") */
#define UI_EV_DESTROY     12   /* the window is going away: free your state */
#define UI_EV_TIMER       13
#define UI_EV_COMMAND     14   /* a button, menu item, accelerator, dialog result or list activation */
#define UI_EV_CHANGED     15   /* a widget's value changed (text edited, slider moved, selection) */
#define UI_EV_THEME       16   /* the theme changed: re-read colours */
/* apps as ring-3 programs (libdvui) */
#define UI_EV_SAVE_STATE    17 /* write your state to ev->state.fd (libdvui opened the file) */
#define UI_EV_RESTORE_STATE 18 /* read it back from ev->state.fd: comes before the window's first PAINT */
#define UI_EV_OPEN          19 /* ev->open.arg: a second launch's argument reached this running app */

struct ui_event {
    int        type;
    ui_window *win;
    ui_widget *widget;     /* the widget concerned (COMMAND, CHANGED, canvas events), else 0 */
    union {
        struct { ui_gc *gc; int x, y, w, h; } paint;    /* the area to paint, gc coordinates */
        struct input_key key;
        struct { int x, y; uint8_t button; uint8_t buttons; uint16_t mods; int clicks; } mouse;  /* clicks: 1, 2 (double) or 3 */
        struct { int x, y; int dy, dx; uint16_t mods; } wheel;  /* dy +1 per detent up */
        struct { int w, h; } resize;
        struct { int id; } timer;
        struct { int id; int value; const char *text; } command;   /* text valid during the call only */
        struct { int fd; const char *key; } state;      /* SAVE_STATE / RESTORE_STATE: fd valid during the call */
        struct { const char *arg; } open;               /* OPEN: valid during the call */
    };
};
/* Handlers return 1 when they handled the event, 0 for the default
 * behaviour (KEY: pass it on; CLOSE: allow the close). */
typedef int (*ui_handler)(const struct ui_event *ev);

/* ---------------------------------------------------------------- windows */
#define UI_POS_CENTER  (-1)
#define UI_POS_CASCADE (-2)
#define UI_WIN_RESIZABLE   0x01
#define UI_WIN_DIALOG      0x02    /* no minimise/maximise, stays above its owner */
#define UI_WIN_MODAL       0x04    /* blocks input to its owner */
#define UI_WIN_NO_CLOSE    0x08
#define UI_WIN_TRANSLUCENT 0x10    /* content background may have alpha */
#define UI_WIN_FULLSCREEN  0x20    /* no frame, covers the whole screen and the taskbar
                                      (the auto-install progress screen); x, y, w, h ignored */
#define UI_WIN_NO_TASKBAR  0x40    /* no taskbar button */
#define UI_WIN_SELF_FILL   0x80    /* the PAINT handler fills the background itself (wm.c does not) */
#define UI_WIN_PRIVATE_TITLE 0x100 /* a Linux program's window: logs show "title (N chars)" */
#define UI_WIN_NO_FRAME    0x200   /* deco-csd: no DeviOS frame (no title bar, no outline): a Wayland program
                                      that draws its own title bar (dv-compositor sets it, wm_frame_set) */
struct module;
struct ui_window_desc {
    const char *title;
    int x, y;              /* frame position, or UI_POS_* */
    int w, h;              /* CONTENT size */
    int min_w, min_h;      /* for resizing; 0 = no minimum */
    uint32_t flags;        /* UI_WIN_* */
    int icon;              /* UI_ICON_* (taskbar button, title bar) */
    ui_window *owner;      /* dialogs: the window they belong to */
    ui_handler on_event;   /* may be 0 */
    void *user;
    struct module *mod;    /* a module's window: on_event runs through the module's
                            * guard, and the window closes when the module goes (unload, reload, crash) */
};
/* Opens (with the open animation) and focuses it.  0 on ENOMEM. */
ui_window *ui_window_open(const struct ui_window_desc *d);
void  ui_window_close(ui_window *w);            /* no CLOSE event; DESTROY follows */
int   ui_window_alive(ui_window *w);            /* 0 once destroyed (handles are not reused for 2^16 opens) */
void *ui_window_user(ui_window *w);
void  ui_window_set_title(ui_window *w, const char *title);
void  ui_window_size(ui_window *w, int *cw, int *ch);          /* content size */
void  ui_window_resize(ui_window *w, int cw, int ch);
void  ui_window_move(ui_window *w, int x, int y);
void  ui_window_focus(ui_window *w);                           /* raise + focus */
void  ui_window_maximize(ui_window *w, int on);
/* Ask for a repaint of part of the content (w < 0: all of it).  Cheap;
 * coalesced; the PAINT comes on a later main-loop iteration. */
void  ui_window_invalidate(ui_window *w, int x, int y, int cw, int ch);
#define UI_CURSOR_ARROW   0
#define UI_CURSOR_IBEAM   1
#define UI_CURSOR_HAND    2
#define UI_CURSOR_WAIT    3
#define UI_CURSOR_CROSS   4
#define UI_CURSOR_RESIZE_H 5
#define UI_CURSOR_RESIZE_V 6
void  ui_window_set_cursor(ui_window *w, int cursor);          /* while the pointer is over the content */
/* Timers: UI_EV_TIMER with this id every interval (repeat) or once. */
int   ui_timer_start(ui_window *w, int id, uint32_t interval_ms, int repeat);
void  ui_timer_stop(ui_window *w, int id);

/* ------------------------------------------------------------------ menus */
#define UI_MI_DISABLED 0x01
#define UI_MI_CHECKED  0x02
struct ui_menu_item {
    const char *label;                 /* 0 = a separator */
    int command;                       /* UI_EV_COMMAND id */
    uint16_t key_mods, key_code;       /* accelerator (MOD_*, KEY_*), 0 = none; shown right-aligned */
    uint32_t flags;                    /* UI_MI_* */
    const struct ui_menu_item *sub;    /* a submenu, or 0 */
    int nsub;
};
struct ui_menu {
    const char *title;                 /* "File" */
    const struct ui_menu_item *items;
    int n;
};
/* A menu bar under the title bar.  Accelerators of the focused window's
 * menu bar are matched before the focused widget sees the key. */
void ui_window_set_menubar(ui_window *w, const struct ui_menu *menus, int n);
void ui_menu_set_flags(ui_window *w, int command, uint32_t flags);   /* enable/check items */
/* A context menu at content coordinates; the choice comes as COMMAND. */
void ui_popup_menu(ui_window *w, int x, int y, const struct ui_menu_item *items, int n);

/* ---------------------------------------------------------------- widgets
 * Rectangles are content coordinates.  `command` is the id carried by the
 * COMMAND/CHANGED events the widget sends to the window's handler.  Anchors
 * say which window edges a widget keeps its distance to on resize (default
 * LEFT|TOP; LEFT|RIGHT stretches it). */
#define UI_ANCHOR_LEFT   0x1
#define UI_ANCHOR_RIGHT  0x2
#define UI_ANCHOR_TOP    0x4
#define UI_ANCHOR_BOTTOM 0x8
ui_widget *ui_label(ui_window *w, int x, int y, int ww, int wh, const char *text, uint32_t align_flags);
ui_widget *ui_button(ui_window *w, int x, int y, int ww, int wh, const char *label, int command);
#define UI_BUTTON_DEFAULT 0x1          /* Enter presses it; accent colour */
void       ui_button_set_style(ui_widget *b, uint32_t style);
ui_widget *ui_icon_button(ui_window *w, int x, int y, int ww, int wh, int icon, const char *tooltip, int command);
/* One-line text field: CHANGED on every edit, COMMAND on Enter.  Selection,
 * clipboard (Ctrl+C/X/V/A), Home/End, word moves (Ctrl+Left/Right). */
ui_widget *ui_textfield(ui_window *w, int x, int y, int ww, int wh, const char *text, int command);
#define UI_TF_PASSWORD 0x1
#define UI_TF_READONLY 0x2
/* a text field or a list with something private (a network's or a computer's name): the log gets "(hidden)" or the
 * row's number instead of the text.  Set it right after making the widget, before a row or text goes in. */
#define UI_WF_PRIVATE  0x100
void       ui_widget_set_private(ui_widget *w, int on);
void       ui_textfield_set_flags(ui_widget *t, uint32_t flags);
void       ui_textfield_select_all(ui_widget *t);
ui_widget *ui_checkbox(ui_window *w, int x, int y, int ww, int wh, const char *label, int checked, int command);
ui_widget *ui_slider(ui_window *w, int x, int y, int ww, int wh, int min, int max, int value, int command);
ui_widget *ui_dropdown(ui_window *w, int x, int y, int ww, int wh, const char *const *items, int n, int selected, int command);
/* List: CHANGED when the selection moves, COMMAND (value = row) on
 * double-click or Enter.  Rows may carry an icon. */
ui_widget *ui_list(ui_window *w, int x, int y, int ww, int wh, int command);
void       ui_list_clear(ui_widget *l);
int        ui_list_add(ui_widget *l, const char *text, int icon);          /* returns the row */
void       ui_list_set_columns(ui_widget *l, const int *widths, int n);    /* '\t' separates columns in text */
int        ui_list_selected(ui_widget *l);                                 /* -1 = none */
void       ui_list_select(ui_widget *l, int row);
ui_widget *ui_progress(ui_window *w, int x, int y, int ww, int wh);
void       ui_progress_set(ui_widget *p, int permille);                    /* 0..1000, -1 = indeterminate */
ui_widget *ui_tabs(ui_window *w, int x, int y, int ww, int wh, const char *const *labels, int n, int command);
ui_widget *ui_group(ui_window *w, int x, int y, int ww, int wh, const char *title);   /* a titled box */
ui_widget *ui_image_view(ui_window *w, int x, int y, int ww, int wh, const struct image *img);  /* scaled to fit; img copied */
/* Canvas: an app-drawn area.  It gets PAINT, KEY (when focused; a click
 * focuses it), mouse and wheel events through its own handler (ev->widget
 * is the canvas).  With scrollbars the toolkit draws them, scrolls on wheel
 * (unless the handler returns 1 for WHEEL) and shifts the paint gc by the
 * scroll offset, so the app paints in content-of-canvas coordinates. */
#define UI_CANVAS_VSCROLL  0x1
#define UI_CANVAS_HSCROLL  0x2
#define UI_CANVAS_FOCUSABLE 0x4
ui_widget *ui_canvas(ui_window *w, int x, int y, int ww, int wh, uint32_t flags, ui_handler on_event, void *user);
void       ui_canvas_set_extent(ui_widget *c, int content_w, int content_h);
void       ui_canvas_scroll_to(ui_widget *c, int sx, int sy);
void       ui_canvas_scroll(ui_widget *c, int *sx, int *sy);
void       ui_canvas_invalidate(ui_widget *c, int x, int y, int ww, int wh);   /* canvas-content coords; ww < 0 = all */
void       ui_canvas_size(ui_widget *c, int *vw, int *vh);                     /* visible size */

/* common */
void  ui_widget_set_text(ui_widget *wd, const char *text);
int   ui_widget_text(ui_widget *wd, char *buf, size_t cap);      /* length, NUL-terminated copy */
void  ui_widget_set_value(ui_widget *wd, int v);                 /* checkbox 0/1, slider, dropdown, tabs */
int   ui_widget_value(ui_widget *wd);
void  ui_widget_enable(ui_widget *wd, int on);
void  ui_widget_show(ui_widget *wd, int on);
void  ui_widget_move(ui_widget *wd, int x, int y, int ww, int wh);
void  ui_widget_set_anchor(ui_widget *wd, uint32_t anchors);
void  ui_widget_focus(ui_widget *wd);
void  ui_widget_destroy(ui_widget *wd);
void *ui_widget_user(ui_widget *wd);
struct ui_rect ui_widget_rect(ui_widget *wd);                    /* content coordinates */

/* ---------------------------------------------------------------- dialogs
 * The async forms send their result to the owner's handler as COMMAND with
 * command.id = `command`, command.value = the button index (-1 closed) and
 * command.text = the path (file dialogs).  The _wait forms are for tasks. */
void ui_message_box(ui_window *owner, const char *title, const char *text, int icon,
                    const char *const *buttons, int nbuttons, int command);
int  ui_message_box_wait(ui_window *owner, const char *title, const char *text, int icon,
                         const char *const *buttons, int nbuttons);
#define UI_FD_OPEN 0
#define UI_FD_SAVE 1
#define UI_FD_DIR  2
#define UI_FD_PRIVATE 0x100     /* | a mode: no folder or file name in the log (an account's photo) */
/* filter: "*.txt;*.c;*.h" or 0 for everything */
void ui_file_dialog(ui_window *owner, int mode, const char *title, const char *start_path,
                    const char *filter, int command);
int  ui_file_dialog_wait(ui_window *owner, int mode, const char *title, const char *start_path,
                         const char *filter, char *out, size_t cap);   /* 0 chosen, -ECANCELED */
/* One-line text prompt (rename, Find, a URL). */
void ui_input_dialog(ui_window *owner, const char *title, const char *prompt, const char *initial, int command);
int  ui_input_dialog_wait(ui_window *owner, const char *title, const char *prompt, const char *initial,
                          char *out, size_t cap);                      /* 0, -ECANCELED */

/* A toast above the tray for ~5 s (sound: SOUND_EV_NOTIFY). */
void ui_notify(const char *title, const char *body, int icon);

/* Clipboard (text only). */
int  ui_clipboard_set(const char *utf8, size_t n);
int  ui_clipboard_get(char *buf, size_t cap);                    /* full length (may be >= cap) */

/* ------------------------------------------------------------------- apps
 * Each package registers its apps at init.  The start menu lists them by
 * category; ui_open_path picks the app by file extension. */
struct ui_app {
    const char *id;          /* "terminal", "editor", "settings", "browser", "files" ... */
    const char *name;        /* "Terminal" */
    const char *category;    /* "System", "Accessories", "Internet", "Settings", "Development" */
    int icon;                /* UI_ICON_* */
    const char *exts;        /* extensions it opens: ".txt .c .h .md" (0 = none) */
    const char *schemes;     /* URL schemes it opens: "http https" (0 = none) */
    void (*launch)(const char *arg);   /* arg: a path, a URL, or 0; runs on task 0 */
};
int ui_app_register(const struct ui_app *app);       /* 0, -ENOSPC (at most 32 apps) */
int ui_app_launch(const char *id, const char *arg);  /* logs "ui: launch <id> <arg>"; 0, -ENOENT */
int ui_app_set_hidden(const char *id, int hidden);   /* its package is removed (1) / installed (0) */
int ui_open_path(const char *path);                  /* by extension; folders open in Files */
int ui_open_url(const char *url);                    /* by scheme */

/* ------------------------------------------------------------------ theme */
#define UI_C_DESKTOP     0
#define UI_C_WINDOW      1   /* window content background */
#define UI_C_SURFACE     2   /* panels, lists, fields */
#define UI_C_RAISED      3   /* buttons */
#define UI_C_BORDER      4
#define UI_C_TEXT        5
#define UI_C_TEXT_DIM    6
#define UI_C_TEXT_DISABLED 7
#define UI_C_ACCENT      8
#define UI_C_ACCENT_TEXT 9   /* text on the accent */
#define UI_C_SELECTION   10
#define UI_C_LINK        11
#define UI_C_ERROR       12
#define UI_C_SUCCESS     13
#define UI_C_COUNT       14
struct ui_theme {
    int      dark;           /* 1 = "Dusk" (dark, default), 0 = "Lilac" (light) */
    ui_color accent;         /* default: teal */
    char     wallpaper[128]; /* a file path, or "" for the built-in wallpaper */
    int      animations;     /* 1 = window and menu animations on */
};
void     ui_theme_get(struct ui_theme *t);
/* Applies at once (UI_EV_THEME to every window) and saves it to
 * /etc/devios/ui.conf.  0 or -errno (a wallpaper that does not decode). */
int      ui_theme_set(const struct ui_theme *t);
ui_color ui_color_of(int role);                      /* UI_C_* in the current theme */
/* appearance: the tints the desktop draws with, made from the accent like the roles (kernel/ui_palette.h) */
#define UI_T_TITLE_ACT0  0   /* active title bar, left end of its gradient */
#define UI_T_TITLE_ACT1  1   /* active title bar, right end (the accent, darkened if white text needs it) */
#define UI_T_TITLE_IN0   2   /* inactive title bar, left */
#define UI_T_TITLE_IN1   3   /* inactive title bar, right; the inactive frame */
#define UI_T_TITLE_TEXT  4   /* text on the active title bar */
#define UI_T_DESK0       5   /* the desktop's gradient without a picture: top */
#define UI_T_DESK1       6   /*   bottom */
#define UI_T_MENU        7   /* menus */
#define UI_T_TOAST       8   /* notifications */
#define UI_T_PANEL       9   /* the Start menu and big popups */
#define UI_T_TIP         10  /* tooltips */
#define UI_T_TIP_TEXT    11
#define UI_T_OUTLINE     12  /* the thin outline around a window */
#define UI_T_DEEP        13  /* a deep background (About's apps page) */
#define UI_T_BAR         14  /* the taskbar (dark in both modes) */
#define UI_T_BAR_TIP     15  /* the taskbar's tooltips */
#define UI_T_LIGHT       16  /* light text and marks on the dark tints (taskbar, ghosts, slider knobs) */
#define UI_T_SHADE       17  /* the dark veil over a window that restarts */
#define UI_T_PILL        18  /* the pill on that veil */
#define UI_T_FB0         19  /* the top of a full-screen dark gradient (to UI_T_BAR) */
#define UI_T_COUNT       20
ui_color ui_tint(int t);                             /* UI_T_* in the current theme, opaque */
#define UI_TINT_A(t, a) ((ui_tint(t) & 0xFFFFFFu) | ((uint32_t)(a) << 24))   /* with alpha a (0..255) */
/* Wallpapers shipped in /usr/share/wallpapers (paths into names[][128]). */
int      ui_wallpaper_list(char names[][128], int max);
/* the desktop's corner text, "DeviOS Build N" and stats;
 * shown by default, the choice kept in /etc/devios/desktop.conf (stats=0/1) */
int      wm_stats_shown(void);
void     wm_stats_set_shown(int on);
/* taskbar.c: the CPU temperature and fans (the sensors module's /proc/sensors)
 * in the taskbar's right piece; shown by default, /etc/devios/sensors.conf show=0/1 */
int      taskbar_sensors_shown(void);
void     taskbar_set_sensors_shown(int on);
void     ui_screen_size(int *w, int *h);

/* ------------------------------------------------------------ display scale
 * (branch scaling) One scale for the whole session, 100..200 percent (the steps Settings offers:
 * 100 125 150 175 200).  A ring-3 program reads it at start: $DV_SCALE, then UI_SCALE_FILE (dv-session and
 * Settings write it), then UI_SCALE_MACHINE, else 100.  Toolkit programs (libdvui's apps, dv-shell, dv-login)
 * lay out and draw in LOGICAL pixels: every ui_* drawing call multiplies by the scale, text is drawn with the
 * faces rendered at the larger size (devios-ui-<pct>.dvf), icons from their larger sources.  dv-compositor works
 * in screen pixels and multiplies its own sizes (UI_SPX).  Only ring-3 programs scale; the kernel draws at 100. */
#define UI_SCALE_FILE    "/run/devios/scale"
#define UI_SCALE_MACHINE "/etc/devios/scale"
int  ui_scale(void);                 /* the session's scale in percent (100 until ui_set_scale or the first read) */
void ui_set_scale(int pct);          /* clamped to 100..200; programs that draw in logical pixels draw at it */
int  ui_scale_read(void);            /* what $DV_SCALE and the files say now (changes nothing) */
int  ui_scale_poll(void);            /* UI_SCALE_FILE read again (at most once a second): 1 when the scale changed
                                        and ui_set_scale took the new one, else 0 */
int  ui_scale_write(int pct);        /* Settings: writes UI_SCALE_MACHINE and UI_SCALE_FILE: 0 or -errno */
#define UI_SPX(v) ((v) * ui_scale() / 100)   /* screen pixels for v logical ones (dv-compositor's own sizes) */
/* 1 (default): ui_set_scale makes this program draw at the scale.  A program whose painters write pixels
 * themselves (ui_gc_pixels: the browser's page, the camera) sets 0 before ui_init: it draws at 100 % and the
 * compositor enlarges its windows (the fallback). */
extern int ui_scale_draws;

/* ------------------------------------------------------------ boot intro
 * Called from kern_main / desktop_run (shared core hooks). */
void intro_begin(void);                          /* right after vga_init: replaces boot_splash */
void intro_progress(int permille, const char *step);   /* between boot steps; cheap */
void intro_caption(const char *text);            /* a line under the progress line ("DeviOS Build 101") */
/* desktop_run, once the first desktop frame is composed in the back buffer
 * (not yet on screen): finishes the intro and cross-fades into it.  Returns
 * with the desktop on screen; logs "intro: done <ms> ms". */
void intro_finish(void);

/* nothing above changed.  Requested by its link
 * markers are in screen coordinates; implemented in wm.c. */
/* The content area's top-left in screen coordinates: 0, or -EINVAL for a
 * dead handle. */
int ui_window_content_pos(ui_window *w, int *sx, int *sy);

/* libdvui is these same toolkit files built with
 * -DUI_BACKEND_WAYLAND for ring 3 (user/libdvui/ui_backend_wl.c is its
 * backend, in place of wm.c).  A ring-3 app's main():
 *     if (ui_init(argc, argv, "<app id>")) return 1;
 *     ... open windows ...
 *     return ui_run();
 * The core's in-kernel windows never call these.  In ring 3, window
 * positions belong to the compositor (ui_window_move does nothing) and the
 * markers (ui: widget ...) are in surface coordinates. */
int  ui_init(int argc, char **argv, const char *app_id);   /* connects to $WAYLAND_DISPLAY: 0 or -errno */
int  ui_run(void);                 /* the main loop: returns when the last window closed (0) or the compositor went away (1) */
void ui_quit(void);                /* ui_run returns after this pass */
/* events: POLLIN 1, POLLOUT 4 (poll's); cb runs on the UI thread */
int  ui_watch_fd(int fd, int events, void (*cb)(int fd, int revents, void *arg), void *arg);
void ui_unwatch_fd(int fd);
int  ui_task_spawn(void (*fn)(void *), void *arg);         /* a thread (in-kernel apps used task_spawn) */
void ui_post(void (*fn)(void *), void *arg);               /* from any thread: fn runs on the UI thread */
void ui_state_changed(ui_window *w);       /* its state changed: saved (SAVE_STATE) within a second */
int  ui_restore_pending(void);            /* DV_RESTORE keys no window has taken yet: open that many windows */
long ui_restore_peek(void *buf, size_t cap); /* the next key's saved state (an app that needs it to open the window) */
void ui_restore_skip(void);               /* that window can't come back: its key is dropped */
/* auto-update: the app has work that is not saved (on 1) or none any more (0).  An update then restarts it only once it
 * is saved or closed (dv-software); /run/dv-unsaved/<pid> holds the app id while it is on.  Ring 3 only */
void ui_app_set_unsaved(int on);
/* A worker thread that calls the toolkit holds the UI lock around those calls (the UI thread holds
 * it except while it waits for events); ui_unlock also wakes the UI thread to paint. */
void ui_lock(void);
void ui_unlock(void);

#endif /* UI_H */
