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
#include "dvsys.h"

#define NLAYERS_SH 31          /* /dev/shell layer ids 1..31 */

struct sh_app {
    char id[48], name[64], cat[32];
    uint32_t flags;            /* SH_APP_* */
    int icon;                  /* UI_ICON_* */
    struct image i48, i24;     /* w 0: none */
};
struct sh_win {
    uint32_t id;               /* the kernel's window handle */
    int app_tag;               /* app index + 1, 0 none */
    uint32_t flags;            /* UI_WIN_* */
    int icon;
    uint32_t state;            /* SH_WIN_* */
    char title[64];
    int x, y, cw, ch, top, z, mb_h;   /* protocol 2: the frame's top-left, content size, content top, stacking */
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

/* requests */
void sh_request(uint32_t op, const void *p, uint32_t len);
void sh_launch(const char *id, const char *arg);
void sh_activate(uint32_t win, int how);
void sh_simple(uint32_t op, uint32_t v);          /* a request whose payload is one u32 (or none: v ignored) */
void sh_buttons(const struct sh_btnrec *b, int n);
typedef void (*sh_menu_cb)(void *arg, int command, int index);
void sh_menu_popup(int x, int y, const struct ui_menu_item *items, int n, const char *title, sh_menu_cb cb, void *arg,
                   int min_w);
const struct sh_app *sh_app_get(int i);
int  sh_app_listed(const struct sh_app *a);
void sh_app_icon(ui_gc *g, const struct sh_app *a, int size, int x, int y);
const struct sh_app *sh_win_app(const struct sh_win *w);   /* the program a window belongs to, for its picture; 0 not known */
void sh_win_icon(ui_gc *g, const struct sh_win *w, int size, int x, int y);   /* sh_wm.c */
const char *sh_log_title(const struct sh_win *w);         /* sh_wm.c: its title as the log may have it */
void sh_spinner(ui_gc *g, int cx, int cy, int r, ui_color c);
uint32_t sh_layer_id(struct ui_layer *l);

/* sh_taskbar.c */
void tb_init(void);
void tb_tick(void);
void tb_dirty(void);
void tb_repaint(void);
int  tb_mouse(const struct input_event *ev, int x, int y);
void tb_leave(void);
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
void wm_ev_winptr(uint32_t win, int part, int fx, int fy, int sx, int sy, uint32_t buttons, uint32_t changed, int clicks);
void wm_ev_hotkey(int key);
void wm_ev_kmenu(const uint8_t *p, uint32_t len);
void wm_ev_note(const uint8_t *p, uint32_t len);
int  wm_key(const struct input_key *k);
void wm_frames_theme(void);
void wm_grab_sync(void);
void sh_wm_tick(void);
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
int  tb_on_quick(int x);              /* sh_taskbar.c: x is on the tray's Volume or Brightness button */
/* sh_desktop.c */
void desk_init(void);
void desk_wallpaper(void);
void desk_wallpaper_done(int is_image);
void desk_repaint(void);
void desk_mouse(const struct input_event *ev, int x, int y, int clicks);
void desk_theme(const struct ui_theme *old);
extern struct ui_layer *desk_layer;
#endif
