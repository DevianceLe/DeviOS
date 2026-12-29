/* devshell.h -- the kernel
 * side of a desktop shell that runs as a ring-3 program (dv-shell).
 *
 * Three devices (devshell.c, devfb.c, devin.c), always there:
 *   /dev/shell  the kernel<->shell channel (records below)
 *   /dev/fb     the screen: mmap of a back buffer and of the visible
 *               framebuffer, FBIO_* ioctls (devfb.c)
 *   /dev/input  a read() stream of struct input_event records (input.h), with
 *               a grab ioctl (devin.c); Ctrl+Alt+Shift+T (the Rescue Terminal)
 *               always reaches the kernel
 *
 * By default (stage 5; shell=userspace says the same) the kernel starts
 * dv-shell (app id "dvshell", /usr/share/applications/dvshell.desktop, from
 * the base package pkg-shell) instead of drawing the kernel's taskbar,
 * Start menu and desktop.  shell=kernel on the command line (/etc/devios/
 * cmdline or fw_cfg) keeps the kernel's own shell; it and the fallback below
 * stay for one release (stage 4), then the kernel shell goes.
 * Until stage 3 the kernel compositor (wm.c) still composites and presents:
 * the shell's taskbar, Start menu, tooltips and desktop are kernel layers
 * whose pixels the shell maps from /dev/shell and draws itself.  If dv-shell
 * is not installed, ends before it is up, or is not up in 20 s, the kernel
 * logs why and falls back to its own shell ("shell: falling back ...").
 *
 * /dev/shell records: { u32 op; u32 len; payload[len] } both ways, little
 * endian, like /dev/dvsession.  One client (the first HELLO wins).
 *  Requests (shell -> kernel)              Events (kernel -> shell)
 *   1 HELLO   u32 version                   101 SCREEN  i32 w, h, work_h, tb_h
 *   2 LOG     char text[]                   102 THEME   struct ui_theme
 *   3 LAYER   u32 id, kind, i32 x, y, w, h, 103 APP     u32 index, count, flags, i32 icon,
 *             u32 argb, i32 radius, shadow,             char id[48], name[64], cat[32],
 *             u32 visible                               u32 w48, h48, w24, h24, px48[], px24[]
 *   4 LFREE   u32 id                        104 WINS    u32 n, then n x { u32 id, app_tag,
 *   5 DAMAGE  u32 id, i32 x, y, w, h                    flags, i32 icon, u32 state, char title[64] }
 *   6 LSET    u32 id, i32 x, y, u32 vis,    105 TRAY    (struct sh_tray)
 *             raise, i32 radius, shadow     106 WIDGETS u32 n, n x { app[48], icon[16], label[48] }
 *   7 ANIM    u32 id, kind, dur, i32 from   107 MOUSE   u32 layer, i32 lx, ly, sx, sy,
 *             x,y,w,h, to x,y,w,h, a0, a1,              u32 buttons, changed, i32 wheel,
 *             u32 then (0, 1 hide, 2 free)              u32 clicks, mods
 *   8 LAUNCH  char id[48], arg[256], u32 has 108 KEY     u16 code, u8 down, repeat, u16 mods,
 *   9 ACTIVATE u32 win, how (0 taskbar               u16 pad, u32 ch (input.h's struct input_key)
 *             click, 1 focus)               109 START   u32 action (0 close, 1 toggle)
 *  10 WIDGET  char app[48]                  110 PICK    u32 serial, cmd
 *  11 BUTTONS u32 n, n x { u32 kind, key,   111 LAYERED u32 id, i32 w, h, stride (then mmap
 *             i32 x, y, w, h }                          /dev/shell at id << 24)
 *  12 POWER   u32 restart                   112 BYE     char why[] (the kernel took over)
 *  13 SETTINGS char page[32]
 *  14 MUTE
 *  15 UPDATES (the tray's Software Update icon)
 *  16 MENU    u32 serial, i32 x, y, min_w, char title[48], u32 n,
 *             n x { u32 cmd, flags, char label[64] } ("" = a separator)
 *  17 DARK    u32 dark
 *  18 STARTST u32 open
 *  19 READY   (the taskbar is drawn: logs "shell: desktop up")
 *  20 NOTIFY  char title[64], body[160]
 *  21 WALLPAPER u32 id: the kernel's wallpaper (already decoded; ring 3
 *             reads a big file slowly) into that LK_DESKTOP layer -> 113 WALLPAPER u32 id, is_image
 *
 * Layer kinds are wm's LK_* (ui_priv.h): LK_TASKBAR, LK_START, LK_TIP and
 * LK_DESKTOP (under every window).  BUTTONS kinds: 1 Start, 2 a pinned app
 * (key = app index), 3 a window (key = its id); wm uses them for the minimise
 * animation and the Start button.  WINS state bits: 1 minimised, 2 focused,
 * 4 restarting (a ghost: draw a spinner).
 *
 * Stage 3 (protocol 2, HELLO version >= 2): the window policy is the shell's.
 * The kernel keeps the windows (their content, the compositor, the apps'
 * protocols) and does what the shell asks; until a version-2 shell is up (or
 * after it is gone) the kernel decides as before.
 *  Requests                                 Events
 *  22 WOP   u32 win, op, i32 x, y, w, h     104 WINS v2: entries of SH_WIN_REC bytes:
 *           op: 1 focus (and raise; a           u32 id, app_tag, flags, i32 icon, u32 state,
 *           minimised one is restored),         char title[64], i32 x, y (frame), cw, ch,
 *           2 minimise, 3 restore,              top (content top), z (stacking, higher is
 *           4 maximise (x = 1 on, 0 off),       above), mb_h, u32 owner id, deco_rev,
 *           5 close (asks the app), 6 move      i32 min_w, min_h
 *           the frame to x, y, 7 frame      114 WINPTR u32 win, part, i32 fx, fy (frame),
 *           x, y, w, h (unmaximises),           sx, sy, u32 buttons, changed, clicks, mods
 *           8 log the geometry markers,         part: 1 title bar, 2 a resize edge (edge
 *           9 drag a maximised window:          bits << 8: 1 left 2 right 4 top 8 bottom),
 *           unmaximise under the pointer        3 a press in the content, 4 the pointer
 *           (x = pointer x, y = frame y,        left the frame, 5 after a press on the
 *           w = pointer's x in the frame)       frame: every event until the buttons are up
 *  23 GRAB  u32 bits: 1 pointer (every      115 DECO  u32 win, u32 map id (mmap /dev/shell at
 *           mouse event to the shell as         id << 24), i32 stride, rows: the window's
 *           MOUSE, layer 0 off its layers),     title-bar buffer; rows UI_TITLE_H.. hold
 *           2 keys (every key as KEY)           the window icon at 16 px (x 0) and 48 px (x 16)
 *  24 DECO  u32 win, i32 w, u32 rev: the    116 KMENU u32 serial, i32 x, y, min_w, above_y,
 *           title bar is drawn (w wide)         char title[48], u32 n, n x { u32 cmd, flags,
 *  25 KPICK u32 serial, i32 cmd, index          u16 key_mods, key_code, char label[64] }:
 *           (index -1: dismissed)               a kernel app's popup menu
 *                                           117 NOTE  char title[64], body[256], u32 icon,
 *                                               u32 px[32 * 32] (icon 0: none)
 *                                           118 HOTKEY u32 key: 1 Alt+Tab, 2 Alt+Shift+Tab
 *                                               (both grab the keys for the shell), 3 Alt+F4,
 *                                               4 Super+Up, 5 Super+Down
 *
 * Window tiling and tabs (wm-tiling, from dv-compositor; the kernel relays both ways as it is, and an
 * older shell or compositor leaves out what it does not know):
 *  Requests                                 Events
 *  22 WOP op 10 TABHIDE x = 1: the window   120 OUTPUTS u32 n, n x { i32 x, y, w, h (the monitor),
 *           is a tab behind another: its        wx, wy, ww, wh (its work area: the taskbar left
 *           layer goes, no task button, the     out) } in screen pixels, the primary first; at
 *           focus moves on; x = 0: it shows     the hello and whenever the monitors change
 *           again, raised and focused       118 HOTKEY 6 Super+Left, 7 Super+Right, 8 Super+PageUp
 *                                               (the tab before), 9 Super+PageDown (the next
 *                                               tab), 10 Super+T (tile the windows),
 *                                               11 Super+Shift+Left, 12 Super+Shift+Right
 *                                               (the window to the monitor beside)
 *
 * Protocol 3 (HELLO version >= 3): the quick-settings popup's
 * levels.  An older shell never sees 119; a protocol-3 shell on an older
 * kernel gets no 119 and keeps the Volume button's old click (mute).
 *  Requests                                 Events
 *  26 VOLUME u32 percent (0..100)           119 LEVELS i32 volume (0..100), muted,
 *  27 BRIGHT u32 percent (1..100; the           sound_ready, brightness (percent,
 *           display driver's backlight)         -1: no backlight on this screen);
 *                                               sent at HELLO and on every change */
#ifndef DEVSHELL_H
#define DEVSHELL_H
#include <stdint.h>
#include "input.h"

struct ui_window;
struct ui_rect;
struct ui_layer;

#define SHQ_HELLO    1
#define SHQ_LOG      2
#define SHQ_LAYER    3
#define SHQ_LFREE    4
#define SHQ_DAMAGE   5
#define SHQ_LSET     6
#define SHQ_ANIM     7
#define SHQ_LAUNCH   8
#define SHQ_ACTIVATE 9
#define SHQ_WIDGET   10
#define SHQ_BUTTONS  11
#define SHQ_POWER    12
#define SHQ_SETTINGS 13
#define SHQ_MUTE     14
#define SHQ_UPDATES  15
#define SHQ_MENU     16
#define SHQ_DARK     17
#define SHQ_STARTST  18
#define SHQ_READY    19
#define SHQ_NOTIFY   20
#define SHQ_WALLPAPER 21
#define SHQ_WOP      22
#define SHQ_GRAB     23
#define SHQ_DECO     24
#define SHQ_KPICK    25
#define SHQ_VOLUME   26     /* protocol 3 */
#define SHQ_BRIGHT   27

#define SH_PROTO     3      /* HELLO's version: 2 = the window policy is the shell's, 3 = LEVELS/VOLUME/BRIGHT */
#define SH_WIN_REC   128
#define SH_DECO_MAP  64     /* deco map ids are SH_DECO_MAP + window slot */
#define SH_DECO_ROWS (UI_TITLE_H + 48)

#define SHE_SCREEN   101
#define SHE_THEME    102
#define SHE_APP      103
#define SHE_WINS     104
#define SHE_TRAY     105
#define SHE_WIDGETS  106
#define SHE_MOUSE    107
#define SHE_KEY      108
#define SHE_START    109
#define SHE_PICK     110
#define SHE_LAYERED  111
#define SHE_BYE      112
#define SHE_WALLPAPER 113
#define SHE_WINPTR   114
#define SHE_DECO     115
#define SHE_KMENU    116
#define SHE_NOTE     117
#define SHE_HOTKEY   118
#define SHE_LEVELS   119    /* protocol 3 */
#define SHE_OUTPUTS  120    /* wm-tiling: the monitors and their work areas */

#define SH_WOP_FOCUS 1
#define SH_WOP_MIN   2
#define SH_WOP_RESTORE 3
#define SH_WOP_MAX   4
#define SH_WOP_CLOSE 5
#define SH_WOP_MOVE  6
#define SH_WOP_GEOM  7
#define SH_WOP_LOG   8
#define SH_WOP_UNMAX_AT 9
#define SH_WOP_TABHIDE 10    /* wm-tiling: x = 1 hidden as a tab behind another, 0 shown again */

#define SH_APP_LISTED   1
#define SH_APP_PINNED   2      /* the taskbar's pinned apps */
#define SH_APP_SPINNED  4      /* X-DeviOS-Pinned: the Start menu's pinned grid first */
#define SH_APP_MANIFEST 8
#define SH_APP_BUILTIN  16     /* the core still has its own launch */

#define SH_WIN_MIN     1
#define SH_WIN_FOCUSED 2
#define SH_WIN_GHOST   4
#define SH_WIN_MAX     8
#define SH_WIN_HIDDEN  16     /* its layer is not shown (the chat panel slid down) */
#define SH_WIN_MODAL   32     /* a modal dialog is open over it */

struct sh_tray {
    int32_t net;               /* 0 none, 1 no link, 2 up */
    int32_t wifi;              /* dBm, 0 = no Wi-Fi link */
    int32_t wired_up;
    int32_t sound_ready, muted;
    int32_t upd_badge;         /* 0, 1 an update, 2 restart to finish */
    char clock[16];            /* "7:45 PM" or "19:45" (clock_fmt_time) */
    char date[64];             /* "Tuesday, 15 December 2026" */
    int32_t upd_toast_h;       /* the kernel's update toast (toasts stack above it) */
};

#define SH_LAYER_SPAN_SHIFT 24 /* mmap offset of layer id: id << 24 (16 MiB each) */

/* /dev/fb ioctls (the program's ioctl numbers; arg points to the struct) */
#define FBIO_GETSIZE 0x46420001u   /* struct fbio_size out */
#define FBIO_ACQUIRE 0x46420002u   /* arg = 1 take the screen (wm stops presenting), 0 give it back */
#define FBIO_PRESENT 0x46420003u   /* struct fbio_rect in (w 0: all): back buffer -> screen */
#define FBIO_BLIT    0x46420004u   /* struct fbio_blit in: copies within the back buffer, or from a
                                      shell layer (handle = its /dev/shell id) into it */
#define FB_MMAP_VISIBLE 0x40000000u /* mmap offset of the visible framebuffer (offset 0: the back buffer) */
struct fbio_size { int32_t w, h, stride, bpp; };
struct fbio_rect { int32_t x, y, w, h; };
struct fbio_blit { uint32_t handle; int32_t sx, sy, dx, dy, w, h; };
/* dv-compositor's calls.  The back buffer (mmap offset 0) is the
 * kernel's own: what the compositor draws there is what PRESENTV shows (one
 * page flip per call with a display driver).  CURSOR picks the pointer's
 * shape (0 arrow 1 I-beam 2 cross 3 resize-h 4 resize-v 5 busy, -1 hidden);
 * the kernel moves it itself. */
#define FBIO_PRESENTV 0x46420005u  /* struct fbio_rects in */
#define FBIO_CURSOR   0x46420006u  /* arg = the shape */
#define FB_RECTS_MAX  64
struct fbio_rects { uint32_t n, pad; struct fbio_rect r[FB_RECTS_MAX]; };
/* multimon (docs/multi-monitor.md): the pointer's range, struct fbio_size in (w, h; the rest 0): the
 * compositor's desktop when it spans several outputs.  Given back to the screen's size at release. */
#define FBIO_BOUNDS   0x46420007u

/* /dev/input ioctl */
#define DVIN_GRAB 0x44490001u      /* arg = 1: events stop reaching the kernel desktop (not the rescue key) */

/* ---- the kernel's calls (taskbar.c, wm.c, session.c) */
void devshell_ended(int code);     /* session.c: the dv-shell process ended (exit status or 128 + signal) */
int  devshell_on(void);            /* dv-shell (not shell=kernel), and no fallback happened */
void devshell_init(void);          /* the three device nodes (session_init) */
void devshell_boot(void);          /* taskbar_init's place: start dv-shell */
void devshell_tick(void);          /* taskbar_tick's place */
void devshell_update(void);        /* taskbar_update's place: windows, widgets or apps changed */
int  devshell_mouse(const struct input_event *ev, int x, int y);   /* taskbar/start layers: 1 */
void devshell_desktop_mouse(const struct input_event *ev, int x, int y, int clicks);
int  devshell_hit(int x, int y);   /* taskbar_hit: on a drawn pixel of the shell's taskbar */
void devshell_start(int action);   /* 0 close the Start menu, 1 toggle it */
int  devshell_start_open(void);
int  devshell_key(const struct input_key *k);   /* while the shell's Start menu is open: 1 */
void devshell_button_rect(struct ui_window *w, struct ui_rect *r);
int  devshell_layer_px(uint32_t id, const uint32_t **px, int *w, int *h);   /* FBIO_BLIT's source */
/* stage 3: the window policy goes to a version-2 shell */
int  devshell_wm(void);            /* a version-2 dv-shell is up: it decides */
void devshell_winptr(struct ui_window *w, int part, const struct input_event *ev, int x, int y, int clicks);
int  devshell_grab(void);          /* SHQ_GRAB bits */
void devshell_grab_mouse(const struct input_event *ev, int x, int y, int clicks);
void devshell_hotkey(int key);
int  devshell_key_fwd(const struct input_key *k);
int  devshell_deco_paint(struct ui_window *w, uint32_t *px, int stride);   /* 1: the shell's title bar copied */
struct ui_menu_item;
int  devshell_menu(int x, int y, const struct ui_menu_item *items, int n, const char *title, struct ui_window *win,
                   void (*cb)(void *, int, int), void *arg, int min_w, int above_y);
int  devshell_notify(const char *title, const char *body, int icon);
int  devshell_is_layer(struct ui_layer *l);
/* wm.c: the shell's window operations */
void wm_shell_op(uint32_t win, int op, int x, int y, int w, int h);
/* devin.c: wm_route's first look at an event: 1 = the grabbing reader took it */
int  devin_take(const struct input_event *ev);
/* the kernel's relay between dv-shell and dv-compositor (devwm.h).
 * The window half above (mouse, keys, title bars, Alt+Tab, wm_shell_op) is
 * dv-compositor's now: user/comp/comp_shell.c. */
void devshell_event(uint32_t op, const void *p, uint32_t len);   /* WMQ_SHEV: an event for the shell */
int  devshell_deco_buf(int slot, uint64_t bytes);                /* WMIO_BUF kind 1 */
int  devshell_up(void);                                          /* the shell runs and is up */
void devshell_stop(void);                                        /* Recovery takes over */
void devshell_relay_resend(void);                                /* a new compositor: the shell's state again */
#endif
