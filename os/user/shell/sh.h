/* sh.h -- dv-shell, the DeviOS desktop shell as a ring-3 program (the userspace shell, stages
 * 1-2).  The protocol with the kernel is kernel/devshell.h; the parts:
 *   dv_shell.c    main, the /dev/shell connection, the mirrors of the
 *                 kernel's windows, apps, tray and widgets, the toolkit's
 *                 backend (layers are /dev/shell layers), menus, --fb
 *   sh_taskbar.c  the taskbar and the Start menu (kernel/taskbar.c's, moved)
 *   sh_desktop.c  the desktop: wallpaper and its icons, the desktop menu */
#ifndef SH_H
#define SH_H
#include "ui_priv.h"
#include "input.h"
#include "image.h"
#include "devshell.h"
#include "dvtray.h"
#include "dvsys.h"

#define NLAYERS_SH 31          /* /dev/shell layer ids 1..31 */

struct sh_app {
    char id[48], name[64], cat[32];
    uint32_t flags;            /* SH_APP_* */
    int icon;                  /* UI_ICON_* */
    struct image i48, i24;     /* w 0: none */
    int hi_icon;               /* scaling: its theme icon (larger sources) for big sizes; 0 not looked up, -1 none */
    int own_icon;              /* DeviOS's own picture in the accent (ui_icon_follow_accent); 0 not looked up, -1 none */
};
struct sh_win {
    uint32_t id;               /* the kernel's window handle */
    int app_tag;               /* app index + 1, 0 none */
    uint32_t flags;            /* UI_WIN_* */
    int icon;
    uint32_t state;            /* SH_WIN_* */
    char title[64];
    int x, y, cw, ch, top, z, mb_h;   /* protocol 2: the frame's top-left, content size, content top, stacking (logical px) */
    int pcw;                          /* scaling: the content width in screen pixels, as the record said (SHQ_DECO) */
    uint32_t owner, deco_rev;
    int min_w, min_h;
};
struct sh_widget { char app[48], icon[16], label[48]; };
struct sh_btnrec { uint32_t kind, key; int32_t x, y, w, h; };

extern struct sh_app sh_apps[64];
extern int sh_napps;
extern struct sh_win sh_wins[32];
extern int sh_nwins;
extern struct sh_widget sh_widgets[8];
extern int sh_nwidgets;
extern struct sh_tray sh_tray;
extern int sh_scr_w, sh_scr_h, sh_work_h;
/* scaling (branch scaling): the shell lays out in logical pixels (gfx_draw_pct, ui_set_scale at start); /dev/shell speaks
 * screen pixels, converted in dv_shell.c (records and pointer in through gfx_lx, rects out through sh_px_rect).
 * sh_tb_h: the taskbar's height, UI_TB_H at 100 % (one more where the rounding leaves a gap at the screen's foot). */
extern int sh_tb_h;
int  sh_lceil(int p);                                 /* the least logical v with gfx_px(v) >= p */

/* requests */
void sh_request(uint32_t op, const void *p, uint32_t len);
void sh_launch(const char *id, const char *arg);
void sh_activate(uint32_t win, int how);
void sh_simple(uint32_t op, uint32_t v);          /* a request whose payload is one u32 (or none: v ignored) */
void sh_buttons(const struct sh_btnrec *b, int n);
typedef void (*sh_menu_cb)(void *arg, int command, int index);
void sh_menu_popup(int x, int y, const struct ui_menu_item *items, int n, const char *title, sh_menu_cb cb, void *arg,
                   int min_w);
#define SH_TRAY_MENU "Tray icon menu"                  /* a program's tray menu (sh_taskbar.c): ui_mk leaves its words out of the log */
void tb_apptray(const uint8_t *p, uint32_t len);       /* SHE_APPTRAY: a program's tray icon (dvtray.h) */
const struct sh_app *sh_app_get(int i);
int  sh_app_listed(const struct sh_app *a);
void sh_app_icon(ui_gc *g, const struct sh_app *a, int size, int x, int y);
const struct sh_app *sh_win_app(const struct sh_win *w);   /* the program a window belongs to, for its picture; 0 not known */
void sh_win_icon(ui_gc *g, const struct sh_win *w, int size, int x, int y);   /* sh_wm.c */
void sh_win_move(uint32_t win, int x, int y);                 /* sh_wm.c: the frame's top-left to x, y */
const char *sh_log_title(const struct sh_win *w);         /* sh_wm.c: its title as the log may have it */
void sh_spinner(ui_gc *g, int cx, int cy, int r, ui_color c);
uint32_t sh_layer_id(struct ui_layer *l);

/* sh_taskbar.c */
void tb_init(void);
void tb_tick(void);
void tb_dirty(void);
void tb_repaint(void);
int  tb_mouse(uint32_t layer, const struct input_event *ev, int x, int y);
void tb_leave(uint32_t layer);
int  tb_is_layer(uint32_t layer);            /* multimon-taskbar: one of the taskbars (one a monitor) */
void tb_use_primary(void);                   /* the next popup opens on the primary's taskbar (the Super key's Start menu) */
void tb_conf_reread(void);                   /* TB_CONF read again now */
/* multimon-taskbar: the monitor of the taskbar last pressed (logical: its left, top, width; foot: its taskbar's top).  The popups a
 * taskbar opens (Start menu, volume, brightness, the clock's list, the tray's menus) open there; the primary's screen by default. */
struct sh_area { int x, y, w, foot; };
void sh_pop_area(struct sh_area *a);
void tb_rescale(void);
void sm_prepare(void);
void sm_tick(void);
void wm_layer_hide_after(struct ui_layer *l);
void sm_toggle(void);
void sm_close(void);
int  sm_is_open(void);
int  sm_mouse(const struct input_event *ev, int x, int y);
int  sm_holds(void);
void sm_key(const struct input_key *k);
extern struct ui_layer *tb_layer, *sm_layer;

/* sh_wm.c: the window policy (stage 3) */
struct sh_win *wm_shwin(uint32_t id);
void wm_ev_wins(void);
void wm_ev_deco(uint32_t win, uint32_t map, int stride, int rows);
void wm_ev_winptr(uint32_t win, int part, int fx, int fy, int sx, int sy, uint32_t buttons, uint32_t changed, int clicks,
                  uint32_t mods);
void wm_frame_redraw(uint32_t win);           /* sh_wm.c: its title bar again, when it looks different */
void sh_wop(uint32_t win, int op, int x, int y, int w, int h);   /* sh_wm.c: SHQ_WOP, logical pixels */

/* sh_tile.c (wm-tiling): docking, tiling and tabs */
void tile_ev_outputs(const uint8_t *p, uint32_t len);
void tile_wins(void);
void tile_key(struct sh_win *w, int key);
void tile_all(void);
void tile_drag(struct sh_win *w, int sx, int sy, int mods);
int  tile_drag_unsnap(struct sh_win *w, int sx, int ny, struct ui_rect *r0, int *dx);
void tile_magnet(const struct sh_win *w, int edges, int mods, struct ui_rect *r);
int  tile_drop(struct sh_win *w, const struct ui_rect *r0, int sx, int sy);
void tile_drag_cancel(void);
int  tile_tabs(uint32_t win);
uint32_t tile_tab_rev(uint32_t win);
void tile_tabs_paint(ui_gc *g, const struct sh_win *w, int bw, int active, ui_color tc);
int  tile_tab_at(const struct sh_win *w, int bw, int fx, int fy, int *close);
void tile_tab_hover(uint32_t win, int tab, int close);
uint32_t tile_tab_press(struct sh_win *w, int k, int close);
void tile_tab_reorder(struct sh_win *w, uint32_t win, int bw, int fx);
int  tile_tab_join(uint32_t win, uint32_t target);
void tile_tab_detach(uint32_t win, int aside);
int  tile_menu_items(const struct sh_win *w, struct ui_menu_item *it, int n);
void tile_menu_cmd(struct sh_win *w, int command);
void tile_rescale(void);
void tile_tick(void);                       /* sh_wm_tick: a drag held at an edge between monitors docks there */
int  tile_timeout(int t);                   /* the main loop's wait while that is pending */
void tile_work_at(int sx, int sy, struct ui_rect *r);   /* the work area of the monitor under a point */
int  tile_monitors(void);                   /* multimon-taskbar: the monitors (1: only the shell's screen known) */
int  tile_taskbars_ok(void);                /* several, and dv-compositor keeps room for a taskbar on each (SH_OUTS_TASKBARS) */
uint32_t tile_outs_gen(void);               /* counts the changes of the list */
void tile_monitor(int i, struct ui_rect *r, int *tb_top);   /* monitor i (0 the primary): its rectangle, its taskbar's top */
int  tile_monitor_of(const struct sh_win *w);               /* the monitor most of a window is on */
void wm_ev_hotkey(int key);
void wm_ev_kmenu(const uint8_t *p, uint32_t len);
void wm_ev_note(const uint8_t *p, uint32_t len);
int  wm_key(const struct input_key *k);
void wm_frames_theme(void);
void wm_grab_sync(void);
void wm_rescale(void);
void sh_wm_tick(void);
/* sh_note.c: the toasts, the notifications socket (user/include/dvnotify.h) and the clock's list of past ones */
void note_show(const char *title, const char *body, const uint32_t *icon32, int icon);
void note_rescale(void);
void note_tick(void);
int  note_mouse(uint32_t id, const struct input_event *ev, int sx, int sy, int left);
int  note_fds(struct dv_pollfd *q, int cap);
void note_ready(const struct dv_pollfd *q, int n);
void nh_toggle(void);
void nh_close(void);
int  nh_is_open(void);
int  nh_mouse(uint32_t id, const struct input_event *ev, int sx, int sy, int left);
int  sh_fd(void);
/* sh_quick.c: the volume and the brightness popup (protocol 3; apart */
#define QS_VOLUME 1
#define QS_BRIGHT 2
struct sh_levels { int vol, muted, ready, bright, known; };   /* LEVELS; bright -1: no backlight; known 0: no LEVELS yet */
extern struct sh_levels sh_lv;
void qs_levels(const uint8_t *p, uint32_t len);
void qs_open(int what, int btn_cx);   /* QS_* */
void qs_close(void);
void qs_toggle(int what, int btn_cx);
int  qs_is_open(void);                /* QS_* or 0 */
int  qs_has_bright(void);             /* there is a backlight */
int  qs_mouse(const struct input_event *ev, int x, int y, uint32_t layer);
int  qs_key(const struct input_key *k);
void qs_wheel_volume(int detents);
void qs_wheel_bright(int detents);
void qs_mute(void);
int  qs_volume(void);                 /* the output's, as shown */
void qs_set_volume(int v, int now_too);
#define QS_W 360                      /* a popup's width */
void qs_frame(ui_gc *g, int h, const char *title);
void qs_track(ui_gc *g, int x0, int w, int cy, int value, int on, int is_hot, int pressed, int muted, int notches);
void qs_speaker(ui_gc *g, int x, int y, ui_color c, int level, int muted);   /* 24x24, as qs_sun and qs_mic */
void qs_sun(ui_gc *g, int x, int y, ui_color c);
/* sh_vol.c: the volume popup and the tray's link to dv-sound (docs/sound-control.md) */
void vp_open(int btn_cx);
void vp_close(void);
int  vp_is_open(void);
void vp_repaint(void);
int  vp_inside(int x, int y);
int  vp_dragging(void);
void vp_mouse(const struct input_event *ev, int x, int y);
int  vp_fd(void);                     /* to poll for DV_POLLIN, -1: not there */
void vp_tick(int events);
int  vp_recording(void);              /* how many programs record */
void vp_recorders(char *b, size_t cap);
void qs_mic(ui_gc *g, int x, int y, ui_color c, int muted);
void qs_tick(void);
int  tb_on_quick(uint32_t layer, int x);   /* sh_taskbar.c: x is on that taskbar's Volume or Brightness button */
/* sh_desktop.c */
void desk_init(void);
void desk_wallpaper(void);
void desk_wallpaper_done(int is_image);
void desk_repaint(void);
void desk_mouse(const struct input_event *ev, int x, int y, int clicks);
void desk_theme(const struct ui_theme *old);
void desk_rescale(void);
void desk_tick(void);                 /* the picture did not come: the gradient after 1.5 s */
int  desk_ready(void);                /* the layer is up with its picture */
extern struct ui_layer *desk_layer;
/* sh_arrive.c: the desktop arrives after the boot intro's hand-over (machine-color) */
#define ARRIVE_END 1350               /* ms: the taskbar, the icons, the tray, the last ripple faded */
extern uint64_t (*arrive_clock)(void);
void arrive_decide(void);             /* at the start, before desk_init and tb_init */
void arrive_tick(void);               /* each round */
void arrive_skip(void);               /* a key or a click: all of it at once */
int  arrive_waiting(void);            /* 1: not yet (no taskbar, no icons) */
int  arrive_ms(void);                 /* ms into it while it plays, else -1 */
int  arrive_timeout(int t);           /* the round's wait */
void tb_arrive(int ms);               /* sh_taskbar.c: the taskbar at ms of the arrival; -1: in its place */
/* sh_home.c: the Simple desktop of the account on the screen (docs/accounts.md; user/login/simple.h) */
#include "../login/simple.h"
extern int sh_simple_on;
extern struct sd_conf sh_sd;
void simple_check(int force);                 /* once a second: the account or its desktop.conf changed */
int  sh_simple_hides(const struct sh_app *a); /* not in the Simple desktop's lists (the search still finds it) */
int  sh_assistant_hides(const struct sh_app *a);   /* DeviBuilder for an account with the Help chat (assistant=chat); the Help chat never */
void home_paint(ui_gc *g, int W, int H);      /* Home on the desktop layer (logical size) */
int  home_mouse(const struct input_event *ev, int x, int y);
void home_leave(void);
void home_tick(void);
void home_show(void);                         /* the taskbar's Home: the windows down, Help closed */
void home_help(int page);
void home_tile_open(int k);
void home_tile_icon(ui_gc *g, int k, int size, int x, int y);
int  sh_sd_app(const char *id);            /* the app of a tile or icon (index in sh_apps), -1 none */
void sh_sd_open(const struct sd_tile *t);  /* an account's tile or icon: its app, or the page in the account's browser */
int  sh_browser_app(void);                 /* the browser for web pages (index in sh_apps): browser=, Chrome, Firefox; -1 none */
#define SH_NO_BROWSER "No web browser is installed: install Chrome or Firefox in Software."
/* the toolkit's icons in the accent (lib/ui/ui_gfx.c): dv-shell asks for them; the teal accent draws them as they are */
int  ui_icons_accent(uint32_t accent);         /* 1: the pictures changed */
int  ui_icons_accent_on(void);
void ui_icon_follow_accent(int icon);          /* an app picture of DeviOS's own (UI_ICON_DYN...) follows too */
/* sh_icons.c: pictures in the style of DeviOS's icons, in the account's accent (light or dark) */
enum { SI_FILES, SI_GLOBE, SI_PLAY, SI_SEARCH };
void sh_style_icon(ui_gc *g, int kind, int size, int x, int y);
int  sh_web_picture(const char *word, const char *url);   /* SI_*: "play", "search", "globe", else from the address */
int  sh_app_is_chrome(const struct sh_app *a);          /* Chrome's entry: the globe, not Google's file */
void sh_wm_min_all(void);                     /* sh_wm.c */
int  sh_simple_note_hidden(const char *title);   /* sh_wm.c: a technical notification, not shown in the Simple desktop */
#endif
