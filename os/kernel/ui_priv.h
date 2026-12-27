/* ui_priv.h -- internals shared by the toolkit's own files (ui_*.c,
 * wm.c, taskbar.c, tracker.c, apps.c, desktop.c, intro.c). Other packages use ui.h only.
 *
 * Pieces:
 *   ui_gfx.c     pixel work: the gc primitives, text, icons, the compositor's
 *                blits, shadows (built -O2)
 *   wm.c         windows, layers, damage, the compositor, input routing,
 *                window animations, Alt+Tab, the pointer
 *   ui_widgets.c every widget
 *   ui_menu.c    menu bars, popup menus, accelerators
 *   ui_dialog.c  message box, file and input dialogs, notifications, clipboard
 *   ui_app.c     app registry, theme + ui.conf, wallpapers, the font files
 *   taskbar.c    taskbar, tray, start menu
 *   tracker.c    the Files app        apps.c   image viewer, text viewer, About
 *   ui_gallery.c the widget gallery    intro.c  the boot intro
 *   desktop.c    the main loop (kloop), the F1 build, self-tests */
#ifndef UI_PRIV_H
#define UI_PRIV_H
#include <stdint.h>
#include <stddef.h>
#include "ui.h"
#include "font.h"
#include "icons.h"
#include "klib.h"
#include "debug.h"
#include "clock.h"
#include "task.h"
#include "vfs.h"
#include "sound.h"
#include "vga.h"

/* ------------------------------------------------------------ metrics */
#ifdef DV_COMPOSITOR                  /* display scale: dv-compositor works in screen pixels, so its frame grows */
#define UI_TITLE_H     UI_SPX(40)
#define UI_WIN_RADIUS  UI_SPX(12)
#else
#define UI_TITLE_H     40
#define UI_WIN_RADIUS  12
#endif
#define UI_MENUBAR_H   30
#define UI_TB_H        52
#define UI_CTRL_H      32
#define UI_CTRL_R      6
#define UI_SB_W        12      /* scrollbar thickness */
#ifdef DV_COMPOSITOR
#define UI_GRIP        UI_SPX(18)
#define UI_EDGE        UI_SPX(5)
#else
#define UI_GRIP        18      /* the resize corner */
#define UI_EDGE        5       /* resize edges inside the frame */
#endif
#define UI_MENU_ROW    30
#define UI_MENU_SEP    9
#define UI_MENU_R      10
#define UI_START_W     520
#define UI_START_H     740
#define UI_START_R     14

/* ------------------------------------------------------------ gc */
struct ui_gc {
    uint32_t *px;              /* target pixels */
    int stride;                /* pixels per row */
    int bw, bh;                /* target size */
    int ox, oy;                /* origin, in target coordinates */
    struct ui_rect clip;       /* target coordinates (x,y,w,h) */
    int argb;                  /* target keeps straight alpha (translucent surfaces) */
    int depth;
    struct { int ox, oy; struct ui_rect clip; } st[8];
};
void gfx_gc_init(ui_gc *g, uint32_t *px, int stride, int w, int h, int argb);
void gfx_gc_clip(ui_gc *g, int x, int y, int w, int h);       /* target coords; intersects */

/* colours */
static inline uint32_t gfx_mix(uint32_t d, uint32_t s, int a)  /* a = 0..256, rgb only */
{
    if (a >= 256) return s & 0xFFFFFF;  /* the borrow of a darker s turned d red (0xFF0100) at 256 */
    uint32_t rb = d & 0xFF00FF, gg = d & 0x00FF00;
    rb += (((s & 0xFF00FF) - rb) * (uint32_t)a >> 8) & 0xFF00FF;
    gg += (((s & 0x00FF00) - gg) * (uint32_t)a >> 8) & 0x00FF00;
    return (rb | gg) & 0xFFFFFF;
}
uint32_t gfx_lerp(uint32_t a, uint32_t b, int t);     /* t 0..256, all four channels */
uint32_t gfx_alpha(uint32_t c, int a);                /* scale c's alpha by a/256 */

/* extras on top of ui.h's drawing calls */
void gfx_clear(ui_gc *g, int x, int y, int w, int h, uint32_t v);   /* set, no blending */
void gfx_hgradient(ui_gc *g, int x, int y, int w, int h, ui_color left, ui_color right);
void gfx_circle(ui_gc *g, int cx2, int cy2, int r2, ui_color c);  /* centre and radius in half pixels */
void gfx_ring(ui_gc *g, int cx2, int cy2, int r2, int t2, ui_color c);
void gfx_round_corners(ui_gc *g, int x, int y, int w, int h, int r, uint32_t outside); /* paint outside of a rounded rect */
int  gfx_text_cp(ui_gc *g, const struct font *f, int x, int y, uint32_t cp, ui_color c);
void gfx_check(ui_gc *g, int x, int y, int s, ui_color c);       /* a check mark in an s x s box */
void gfx_chevron(ui_gc *g, int cx, int cy, int s, int dir, ui_color c);   /* dir 0 down 1 up 2 right 3 left */
const uint8_t *gfx_corner(int r);                   /* r x r coverage of a quarter disc (top-left) */
int  gfx_text_n(ui_gc *g, const struct font *f, int x, int y, const char *s, int n, ui_color c);

/* scaling (ring 3, lib/ui/ui_gfx.c): the scale a gc draws at.  A gc's ox, oy and clip stay in target (screen)
 * pixels; the ui_* calls take logical coordinates and map them with gfx_px.  gfx_gc_init's w, h are the target's
 * real size.  ui_gc_pixels gives target pixels: a custom painter converts with gfx_px / gfx_lx.  In dv-compositor
 * gfx_draw_pct stays 100 (ui_scale_draws = 0 before ui_set_scale): it works in screen pixels. */
extern int gfx_draw_pct;             /* 100 = no scaling */
extern int ui_scale_draws;           /* 1 (default): ui_set_scale also sets gfx_draw_pct */
int  gfx_px(int v);                  /* logical -> target pixels (floor), for edges */
int  gfx_lx(int p);                  /* target -> logical pixels (floor), for input and sizes */
int  gfx_pw(int v);                  /* a thickness or radius: v scaled and rounded, at least 1 when v >= 1 */
void gfx_gc_clip_l(ui_gc *g, int x, int y, int w, int h);   /* gfx_gc_clip of a rect in gc (logical) coordinates */
const struct font *ui_font_hi(const struct font *f);   /* the face f is drawn with at gfx_draw_pct (f itself at 100) */
const struct font *ui_font_px(int role);               /* a role's face with screen-pixel metrics at ui_scale() */

/* icons, decoded at start-up (ARGB, sizes 16 24 32 48) */
void gfx_icons_init(void);
const uint32_t *gfx_icon_px(int icon, int size);
void gfx_icon_tint(ui_gc *g, int icon, int size, int x, int y, ui_color tint);
int  gfx_icon_symbolic(int icon);

/* compositor helpers (the back buffer is 0x00RRGGBB, vga_w per row) */
struct gfx_blit {
    const uint32_t *px; int stride;      /* source surface */
    int argb;                            /* source has alpha */
    int sw, sh;                          /* source size */
    int dx, dy, dw, dh;                  /* destination rect (scaled when != sw x sh) */
    int radius;                          /* rounded corners of the destination rect */
    int opacity;                         /* 0..256 */
};
void gfx_blit_layer(uint32_t *dst, int dstride, const struct ui_rect *clip, const struct gfx_blit *b);
void gfx_shadow_init(void);
#define GFX_SH_NONE     0
#define GFX_SH_SMALL    1       /* menus, toasts, tooltips */
#define GFX_SH_INACTIVE 2       /* 20 px blur, 25 % */
#define GFX_SH_ACTIVE   3       /* 32 px blur, 45 %, offset (0, 10) */
int  gfx_shadow_extent(int kind, struct ui_rect *r);   /* grows r to the shadow's bounds */
void gfx_shadow(uint32_t *dst, int dstride, const struct ui_rect *clip, int kind,
                int x, int y, int w, int h, int radius, int opacity);
void gfx_copy_rect(uint32_t *dst, int dstride, const uint32_t *src, int sstride, const struct ui_rect *r);

/* text helpers */
int  ui_utf8_next(const char *s, int n, int *i);    /* decode at *i (n bytes), advance */
int  gfx_text_width_cp(const struct font *f, uint32_t cp);

/* ------------------------------------------------------------ layers */
#define LK_WINDOW  1
#define LK_TASKBAR 2
#define LK_START   3
#define LK_MENU    4
#define LK_TOAST   5
#define LK_ALTTAB  6
#define LK_TIP     7
#define LK_DRAG    8
#define LK_DESKTOP 9      /* the userspace shell's desktop, under every window (band 0) */

#define AN_NONE     0
#define AN_OPEN     1
#define AN_CLOSE    2
#define AN_MIN      3
#define AN_RESTORE  4
#define AN_MAX      5
#define AN_FADE_IN  6
#define AN_FADE_OUT 7
#define AN_SLIDE    8

struct ui_layer {
    int used, visible;
    int kind;
    int x, y, w, h;            /* resting rect, screen */
    uint32_t *px;              /* surface: w x h (stride pw) */
    int pw, ph;                /* allocated size */
    int radius;
    int opacity;               /* resting 0..256 */
    int shadow;                /* GFX_SH_* */
    int argb;
    /* animation */
    int anim;
    uint64_t t0;
    int dur;
    struct ui_rect r0, r1;
    int a0, a1;
    void (*done)(struct ui_layer *l);
    void *owner;
    /* what is drawn now */
    struct ui_rect dr;
    int da;
    int band;                  /* stacking band: LK_* order */
    int ext;                   /* px is the caller's (wm_layer_new_ext): never freed here */
};
struct ui_layer *wm_layer_new(int kind, int x, int y, int w, int h, int argb);
void wm_layer_free(struct ui_layer *l);
/* a layer over pixels the caller owns (w x h, stride w), e.g. /dev/shell's */
struct ui_layer *wm_layer_new_ext(int kind, int x, int y, int w, int h, int argb, uint32_t *px);
int  wm_layer_resize(struct ui_layer *l, int w, int h);   /* reallocates the surface; 0 / -ENOMEM */
void wm_layer_move(struct ui_layer *l, int x, int y);
void wm_layer_show(struct ui_layer *l, int on);
void wm_layer_raise(struct ui_layer *l);
void wm_layer_damage(struct ui_layer *l);                 /* its whole drawn area incl. shadow */
void wm_layer_damage_rect(struct ui_layer *l, int x, int y, int w, int h);  /* surface coords */
void wm_layer_animate(struct ui_layer *l, int kind, int dur_ms, struct ui_rect from, struct ui_rect to,
                      int a_from, int a_to, void (*done)(struct ui_layer *));
void wm_layer_gc(struct ui_layer *l, ui_gc *g);          /* a gc over the whole surface */
struct ui_layer *wm_layer_at(int x, int y);               /* topmost visible, not animating out */

/* ------------------------------------------------------------ damage + compose */
void wm_damage(int x, int y, int w, int h);
void wm_damage_all(void);
int  wm_compose(void);           /* paint dirty windows, compose + present; 1 if anything drew */
int  wm_animating(void);
void wm_tick(void);              /* animations, timers, deferred closes, the clock */
uint64_t wm_now(void);           /* clock_ms */
int  wm_anim_ms(int ms);         /* scaled by ui.anim_scale; 0 when animations are off */
extern int wm_compose_us_last;   /* last compose's time (uiperf) */
int wm_worker_pct(uint64_t el);
/* wm_worker.c: the compositor's worker CPU.  Call wm_worker_wait() before
 * writing or freeing a layer's pixels, the wallpaper or the stats pixels, or touching the framebuffer. */
void wm_worker_wait(void);
int  wm_worker_busy(void);
int  wm_worker_post(void);
int  wm_worker_self(void);
int  wm_worker_running(void);
/* A PAINT handler may hand its pixel work to the worker: wm_paint_defer copies the gc and returns an op whose
 * p/a/b/c the handler fills; fn(op) runs on the worker before the frame is composed (or on CPU 0 right after
 * the windows are painted).  0: paint now.  Everything fn reads must stay valid until wm_worker_wait()
 * returns (free or replace it only after that). */
struct wm_dpaint { void (*fn)(struct wm_dpaint *op); ui_gc g; void *p; int a, b, c; uint32_t col; };
struct wm_dpaint *wm_paint_defer(void (*fn)(struct wm_dpaint *op), const ui_gc *g);   /* the compositor worker CPU's busy share of el us, percent */
extern uint64_t wm_idle_us;      /* time the desktop loop spent halted in kloop_idle (uiperf) */

/* the desktop background (wallpaper scaled to the screen) */
extern uint32_t *wm_wallpaper;   /* vga_w x vga_h */
int  wm_set_wallpaper_img(const struct image *img);   /* scale into the background */
int  wm_wallpaper_is_image(void);
extern int ui_launching_app;     /* app index + 1 while its launch() runs (taskbar grouping) */
void wm_wallpaper_gradient(void);

/* ------------------------------------------------------------ windows */
struct ui_mbflag { int command; uint32_t flags; };
struct ui_timer_rec;

struct ui_window {
    int used;
    uint16_t gen;
    char title[64];
    uint32_t flags;
    int icon;
    ui_window *owner;          /* handle */
    ui_handler on_event;
    void *user;
    struct module *mod;        /* on_event's module (ui_window_desc.mod) */
    int x, y;                  /* frame top-left, screen */
    int cw, ch;                /* content size */
    int min_w, min_h;
    int mb_h;                  /* menu bar height (0 or UI_MENUBAR_H) */
    struct ui_layer *L;
    int maximized;
    struct ui_rect restore;    /* frame rect before maximise */
    int minimized;
    int closing;               /* close requested: DESTROY pending */
    int destroyed;
    uint32_t seq;              /* opening order */
    int modal_count;           /* modal dialogs open over it */
    /* damage within the content (content coordinates), coalesced */
    struct ui_rect dirty;
    int has_dirty;
    int frame_dirty;           /* title bar / menu bar need a repaint */
    /* widgets */
    ui_widget *widgets, *focus, *hover, *capture, *def_button;
    /* menu bar */
    const struct ui_menu *menus;
    int nmenus;
    int mb_open;               /* index of the open menu bar menu, -1 */
    int mb_hover;
    struct ui_mbflag mbflags[48];
    int nmbflags;
    int cursor;
    int hover_btn, press_btn;  /* title buttons: 1 close 2 max 3 min */
    int app_tag;               /* which built-in app (taskbar grouping), 0 */
    int ptr_in;                /* pointer over the content (MOUSE_LEAVE) */
    /* a ghost -- the app behind this window is restarting (wm_ghost_*) */
    int ghost;                 /* 0, WM_GHOST_UPDATING, _RESTARTING, _PLACEHOLDER */
    uint32_t *ghost_px;        /* the content as the app left it, dimmed (ghost_w x ghost_h) */
    int ghost_w, ghost_h;
    uint64_t ghost_t0;
    char ghost_text[96];
    void (*ghost_cb)(void *arg, int button);   /* placeholder buttons (index), -1 = the window closed */
    void *ghost_arg;
    ui_widget *ghost_btn[3];
    int ghost_nbtn;
};
struct ui_window *wm_win(ui_window *h);            /* 0 if stale */
const char *wm_log_title(const struct ui_window *w);   /* the title for logs (wm.c) */
ui_window *wm_handle(struct ui_window *w);
struct ui_window *wm_focused(void);
int  wm_win_count(void);
struct ui_window *wm_win_by_index(int i);
int  wm_z_index(struct ui_window *w);              /* among window layers, bottom = 0; -1 */          /* in opening order; 0 past the end */
void wm_frame_rect(struct ui_window *w, struct ui_rect *r);       /* screen */
void wm_content_rect(struct ui_window *w, struct ui_rect *r);     /* screen */
int  wm_content_top(struct ui_window *w);          /* TITLE + menu bar */
void wm_invalidate_frame(struct ui_window *w);
void wm_restore(struct ui_window *w);              /* un-minimise */
void wm_minimize(struct ui_window *w);
void wm_win_slide(struct ui_window *w, int show, int x, int dur);   /* the bubble's panel rises from the taskbar */
void wm_request_close(struct ui_window *w);        /* sends UI_EV_CLOSE, closes unless vetoed */
int  wm_send(struct ui_window *w, struct ui_event *ev);
void wm_log_geometry(struct ui_window *w);         /* wm: open / ui: content / ui: widget markers */
void wm_theme_changed(void);
void wm_set_capture_none(void);
/* pointer events while a Wayland popup holds a grab; 1 = taken */
int  wl_grab_mouse(int x, int y, uint8_t pressed, uint8_t released, int wheel, int hwheel, int moved);
int  wm_screen_w(void);
int  wm_work_h(void);                              /* screen height above the taskbar */
/* wm_stats.c: "DeviOS Build N" and stats in the top-right corner, at the wallpaper's level */
void wm_stats_paint(uint32_t *bb, int stride, const struct ui_rect *r);   /* compose_rect, after the wallpaper */
void wm_stats_frame(const struct ui_rect *job, int n);                    /* wm_compose, after a present */
void wm_stats_tick(void);                                                 /* wm_tick: once a second */
/* ghosts.  A ghost keeps the window where it is
 * with its last frame, dimmed, a spinner and "Updating..." / "Restarting...";
 * input to it is dropped and the pointer shows WAIT over it.  The window's
 * handler and user pointer are replaced until wm_ghost_claim hands it to the
 * new instance (150 ms crossfade).  A placeholder is a ghost turned into a
 * message with buttons (Reopen ...); its close button works (cb gets -1). */
#define WM_GHOST_UPDATING    1
#define WM_GHOST_RESTARTING  2
#define WM_GHOST_PLACEHOLDER 3
int  wm_ghost_begin(ui_window *h, int kind);       /* snapshot the content; 0, -EINVAL, -ENOMEM */
void wm_ghost_placeholder(ui_window *h, const char *text, const char *const *buttons, int nbuttons,
                          void (*cb)(void *arg, int button), void *arg);
int  wm_ghost_claim(ui_window *h, ui_handler on_event, void *user);   /* 0, -EINVAL */
int  wm_ghost_kind(ui_window *h);                  /* WM_GHOST_*, 0 = not a ghost (or a stale handle) */
int  wm_ghost_count(void);                         /* windows that are ghosts (the taskbar's spinners) */
void wm_spinner(ui_gc *g, int cx, int cy, int r, ui_color c);   /* the busy spinner at its current phase */
struct ui_window *wm_win_slot(int slot);           /* any used window by slot (0..), even a closing one; 0 */
void wm_taskbar_button_rect(struct ui_window *w, struct ui_rect *r);  /* where minimise flies */

/* the main loop's pieces (desktop.c drives them) */
void wm_init(void);
void wm_route(const struct input_event *ev);
void wm_pointer(int *x, int *y);
void wm_cursor_update(void);                       /* draw / move the pointer on screen */
extern int wm_build_requested;                     /* F1: desktop.c runs the build */
void wm_present_enable(int on);                    /* off while the intro owns the screen */
int  wm_next_timer_ms(void);                       /* ms to the next ui timer, -1 none */

/* ------------------------------------------------------------ widgets */
#define WT_LABEL     1
#define WT_BUTTON    2
#define WT_ICONBTN   3
#define WT_TEXTFIELD 4
#define WT_CHECKBOX  5
#define WT_SLIDER    6
#define WT_DROPDOWN  7
#define WT_LIST      8
#define WT_PROGRESS  9
#define WT_TABS      10
#define WT_GROUP     11
#define WT_IMAGE     12
#define WT_CANVAS    13

struct ui_list_row { char *text; int icon; };

struct ui_widget {
    struct ui_window *win;
    ui_widget *next;
    int type;
    int x, y, w, h;            /* content coordinates */
    uint32_t anchors;
    int ax_r, ax_b;            /* distance to the right / bottom edge when anchored */
    int command;
    int enabled, visible;
    uint32_t flags;            /* per type: align, style, textfield flags, canvas flags */
    char *text;                /* label / button text / textfield contents */
    int tlen, tcap;
    int value, vmin, vmax;
    int hover, pressed;
    /* textfield */
    int cur, sel, scroll_x;
    /* list / dropdown / tabs */
    struct ui_list_row *rows;
    int nrows, rcap;
    int cols[8], ncols;
    int top;                   /* first visible row / scroll offset in px */
    int hot;                   /* row under the pointer */
    char **items;              /* dropdown / tabs labels (copied) */
    int nitems;
    /* canvas */
    ui_handler on_event;
    void *user;
    int ext_w, ext_h, sx, sy;
    int sb_drag;               /* 0, 1 vertical thumb, 2 horizontal thumb */
    int sb_grab;
    /* image */
    struct image img;
    int tip_icon;
    char *tip;
    int logged;                /* marker printed for the current geometry */
};
void ui_widgets_paint(struct ui_window *w, ui_gc *g, const struct ui_rect *dirty);
void ui_widget_paint_one(ui_widget *wd, ui_gc *g);
ui_widget *ui_widget_at(struct ui_window *w, int x, int y);   /* content coords */
int  ui_widget_mouse(ui_widget *wd, const struct ui_event *ev);   /* content coords in ev */
int  ui_widget_key(ui_widget *wd, const struct ui_event *ev);
int  ui_widget_focusable(ui_widget *wd);
void ui_widget_focus_next(struct ui_window *w, int back);
void ui_widgets_free(struct ui_window *w);
void ui_widgets_relayout(struct ui_window *w, int old_cw, int old_ch);
void ui_widgets_log(struct ui_window *w);
void ui_widget_invalidate(ui_widget *wd);
void ui_widget_blur(ui_widget *wd);
int  ui_widget_wants_tick(void);                      /* blinking caret, indeterminate progress */
void ui_widgets_tick(void);
int  ui_widget_canvas_paint(ui_widget *wd, ui_gc *g, const struct ui_rect *dirty);
void ui_widget_set_dropdown_value(ui_widget *wd, int v);   /* from the dropdown's menu */

/* ------------------------------------------------------------ menus */
int  ui_menu_open_any(void);
void ui_menu_close_all(void);
int  ui_menu_route_mouse(const struct input_event *ev, int x, int y);   /* 1 = consumed */
int  ui_menu_route_key(const struct input_key *k);
void ui_menubar_paint(struct ui_window *w, ui_gc *g);
int  ui_menubar_mouse(struct ui_window *w, int x, int y, int down);     /* content-top-relative */
int  ui_menubar_accel(struct ui_window *w, const struct input_key *k);
void ui_menubar_log(struct ui_window *w, const char *esc_title);
uint32_t ui_menu_flags(struct ui_window *w, int command, uint32_t base);
/* a menu not tied to a window's handler: the callback gets the chosen item */
typedef void (*ui_menu_cb)(void *arg, int command, int index);
void ui_menu_popup_cb(int sx, int sy, const struct ui_menu_item *items, int n, const char *title,
                      ui_menu_cb cb, void *arg, int min_w);
void ui_menu_drop(void);                              /* a window closed: drop its menus */

/* ------------------------------------------------------------ dialogs, toasts */
struct ui_dent { char name[VFS_NAME_MAX + 1]; int dir; uint64_t size; };
int  ui_dir_read(const char *path, struct ui_dent **out);   /* sorted, folders first; count or -errno */
int  ui_icon_for(const char *name, int dir);
void desktop_iterate(void);              /* one main-loop pass (nested loops of the stub's _wait forms) */
void ui_toast_tick(void);
int  ui_toast_animating(void);
void ui_dialog_window_closed(struct ui_window *w);

/* ------------------------------------------------------------ apps, theme */
struct ui_app_rec {
    struct ui_app app;
    int builtin_fallback;      /* chosen only when no other app matches */
    int pinned;
    /* an entry from /usr/share/applications/<id>.desktop */
    int manifest;              /* 1: name, category, icon, exts, schemes below come from the manifest */
    int nodisplay;             /* NoDisplay=true, or its manifest was removed: not listed, not launched */
    int start_pinned;          /* X-DeviOS-Pinned=true: in the Start menu's pinned grid */
    int instance, restore;     /* SESS_INST_*, SESS_RESTORE_* (session.h) */
    int seen;                  /* the last manifest scan found it */
    int hidden;                /* ui_app_set_hidden: its package is removed */
    char *exec;                /* Exec= */
    char *comment;             /* Comment= */
    char *mime;                /* MimeType= */
    char *strs;                /* the manifest's strings (one allocation) */
    struct image icon48, icon24;   /* /usr/share/icons/devios/<48|24>/<Icon>.png (w = 0: none) */
    struct ui_app builtin;     /* the core's own entry this manifest replaced (launch 0: none) */
};
int  ui_app_count(void);
const struct ui_app_rec *ui_app_get(int i);
int  ui_app_find(const char *id);                 /* index or -1 */
int  ui_app_listed(const struct ui_app_rec *a);   /* shown in the Start menu */
void ui_app_icon(ui_gc *g, const struct ui_app_rec *a, int size, int x, int y);
int  ui_app_register_builtin(const struct ui_app *app, int fallback, int pinned);
/* (re)read /usr/share/applications; 1 when the list changed */
int  ui_app_scan_manifests(void);
struct ui_app_rec *ui_app_rec_mut(int i);
extern struct ui_theme ui_cur_theme;
extern ui_color ui_pal[UI_C_COUNT];
extern ui_color ui_tints[UI_T_COUNT];         /* appearance: UI_T_* (ui_tint) */
int ui_wallpaper_is_builtin(const char *path); /* appearance: the default picture, tinted to the accent */
void ui_theme_init(void);                 /* defaults, then /etc/devios/ui.conf */
void ui_theme_apply(const struct ui_theme *t);   /* apply without saving (a theme the compositor sent) */
int  ui_backend_launch(const char *id, const char *arg);  /* ring 3: launch through the session (dv_session.launch) */
void ui_fonts_load(void);                 /* /usr/share/fonts/devios-ui.dvf */
int  ui_wallpaper_apply(const char *path);   /* "" = built-in */
struct image;
/* machine-color: who draws the built-in picture in an accent (dv-compositor: comp_wallgen.c, the boot intro's horizon,
 * kept in /var/cache/devios/wallpaper); 0 and img (kmalloc'd), the file's name in name; else the shipped picture, turned */
extern int (*ui_wallpaper_make)(uint32_t accent, struct image *img, char *name, size_t cap);
ui_color ui_title_c0(int active);
ui_color ui_title_c1(int active);
extern int ui_anim_scale;

/* ------------------------------------------------------------ the shell */
void taskbar_init(void);
void taskbar_update(void);                /* windows / focus / titles changed */
void taskbar_tick(void);                  /* the clock */
int  taskbar_mouse(const struct input_event *ev, int x, int y);   /* 1 consumed */
void taskbar_button_rect(struct ui_window *w, struct ui_rect *r);
int  taskbar_hit(int x, int y);       /* (x, y) on one of the taskbar's pieces */
void start_menu_toggle(void);
int  start_menu_open(void);
void start_menu_close(void);
int  start_menu_key(const struct input_key *k);
int  start_menu_mouse(const struct input_event *ev, int x, int y);
extern struct ui_layer *taskbar_layer;

void files_register(void);                /* tracker.c */
int  files_open(const char *path);
void apps_register(void);                 /* apps.c */
void gallery_register(void);              /* ui_gallery.c */
void ui_selftests_register(void);         /* desktop.c */

/* ------------------------------------------------------------ helpers */
#define UI_MKR_MAX 200
void ui_mk(const char *fmt, ...) __attribute__((format(printf, 1, 2)));   /* one marker line */
int  ui_rect_hit(const struct ui_rect *r, int x, int y);
int  ui_rect_isect(struct ui_rect *out, const struct ui_rect *a, const struct ui_rect *b);
void ui_rect_union(struct ui_rect *a, const struct ui_rect *b);
int  ui_ease(int t1024);                  /* ease-out cubic, 0..1024 */
const char *ui_basename(const char *p);
void ui_path_join(char *out, size_t cap, const char *dir, const char *name);
void ui_path_parent(char *out, size_t cap, const char *path);
int  ui_ext_is(const char *path, const char *exts);   /* exts ".txt .c" */

#endif
